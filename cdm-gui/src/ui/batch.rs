//! Batch Add dialog. Parsing stays in the model and enqueueing uses daemon IPC.

use std::{fs::File, io::Read, path::Path};

use crate::{
    daemon,
    ipc::AddOptions,
    model::{
        Category, Dialog, Queue,
        batch::{BatchAddDraft, BrowserBatch, LinkKind, MAX_BATCH_TEXT_BYTES},
    },
};
use gpui_kit::component::{
    ActiveTheme as _, Disableable as _, IndexPath, Sizable as _, WindowExt as _,
    button::ButtonVariants as _,
    checkbox::Checkbox,
    input::{InputEvent, InputState, Textarea, TextareaState},
    notification::Notification,
    pagination::Pagination,
    select::{SearchableVec, SelectEvent, SelectState},
};
use gpui_kit::{
    App, Context, Div, Entity, Focusable as _, PathPromptOptions, Render, SharedString,
    Subscription, WeakEntity, Window, div, prelude::*, px,
};

use super::{
    RootView, components,
    components::ButtonLabel as _,
    dialogs::{category_choice_id, category_choices, destination_path},
    forms,
    tokens::*,
};

impl RootView {
    pub(super) fn open_batch_add(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.show_batch_add(None, window, cx);
    }

    pub(super) fn open_browser_batch(
        &mut self,
        batch: BrowserBatch,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.show_batch_add(Some(batch), window, cx);
    }

    fn show_batch_add(
        &mut self,
        batch: Option<BrowserBatch>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let model = &self.model.downloads;
        let queues = model
            .queues()
            .iter()
            .filter(|queue| queue.id != 1)
            .cloned()
            .collect();
        let categories = model.categories().to_vec();
        let add = &model.dialogs.add;
        let folder = if add.folder.is_empty() {
            self.model.default_folder.clone()
        } else {
            add.folder.clone()
        };
        let root = cx.entity().downgrade();
        let view = cx.new(|cx| {
            BatchAddDialog::new(root.clone(), folder, queues, categories, batch, window, cx)
        });
        self.model.downloads.dialogs.open(Dialog::BatchAdd);
        self.dialog_error = None;
        window.open_dialog(cx, move |dialog, window, cx| {
            let root = root.clone();
            let close = root.clone();
            let view = view.clone();
            let width = px(FORM_WIDTH).min((window.viewport_size().width - px(INSET)).max(px(0.)));
            let footer = view.read(cx).footer(view.clone(), move |window, cx| {
                if let Some(root) = close.upgrade() {
                    root.update(cx, |root, cx| root.close_batch_add(cx));
                }
                window.close_dialog(cx);
            });
            dialog
                .centered()
                .w(width)
                .px(px(FORM_INSET))
                .py(px(INSET))
                .title(Text::Title.style(div()).child("Batch Add"))
                .child(
                    div()
                        .id("batch-form-scroll")
                        .max_h((window.viewport_size().height - px(TOOLBAR * 3.)).max(px(0.)))
                        .overflow_y_scroll()
                        .child(view),
                )
                .footer(footer)
                .on_close(move |_, _, cx| {
                    if let Some(root) = root.upgrade() {
                        root.update(cx, |root, cx| root.close_batch_add(cx));
                    }
                })
        });
        cx.notify();
    }

    fn close_batch_add(&mut self, cx: &mut Context<Self>) {
        if self.model.downloads.dialogs.is_open(Dialog::BatchAdd) {
            self.model.downloads.dialogs.close();
            cx.notify();
        }
    }
}

struct BatchAddDialog {
    root: WeakEntity<RootView>,
    draft: BatchAddDraft,
    input: Entity<TextareaState>,
    preview: Entity<TextareaState>,
    folder: Entity<InputState>,
    queue: Entity<SelectState<SearchableVec<String>>>,
    queues: Vec<Queue>,
    category: Entity<SelectState<SearchableVec<String>>>,
    categories: Vec<Category>,
    importing: bool,
    submitting: bool,
    import_error: Option<&'static str>,
    summary: Option<String>,
    browser: Option<BrowserReview>,
    _subscriptions: [Subscription; 2],
}

impl BatchAddDialog {
    fn new(
        root: WeakEntity<RootView>,
        folder: String,
        queues: Vec<Queue>,
        categories: Vec<Category>,
        batch: Option<BrowserBatch>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let input = cx.new(|cx| {
            TextareaState::new(window, cx)
                .rows(4)
                .placeholder("https://example.com/part_[01-20].zip")
        });
        let preview = cx.new(|cx| TextareaState::new(window, cx).rows(5));
        let draft = BatchAddDraft::new(folder);
        let folder = forms::new_input(window, cx, draft.folder(), "Download folder");
        let category = category_choices(&categories, 0, window, cx);
        let queue = cx.new(|cx| {
            let labels: Vec<_> = std::iter::once("Default queue".into())
                .chain(queues.iter().map(|q| q.name.clone()))
                .collect();
            SelectState::new(
                SearchableVec::new(labels),
                Some(IndexPath::new(0)),
                window,
                cx,
            )
        });
        let subscriptions = [
            cx.subscribe_in(&input, window, |this, _, event: &InputEvent, window, cx| {
                if matches!(event, InputEvent::Change) {
                    this.update_preview(window, cx);
                }
            }),
            cx.subscribe(&folder, |this, folder, event: &InputEvent, cx| {
                if matches!(event, InputEvent::Change) {
                    this.draft.set_folder(folder.read(cx).value().to_string());
                    cx.notify();
                }
            }),
        ];
        Self {
            root,
            draft,
            input,
            preview,
            folder,
            queue,
            queues,
            category,
            categories,
            importing: false,
            submitting: false,
            import_error: None,
            summary: None,
            browser: batch.map(|batch| BrowserReview::new(batch, window, cx)),
            _subscriptions: subscriptions,
        }
    }

    fn is_editable(&self) -> bool {
        !self.submitting && self.summary.is_none()
    }

    fn is_ready(&self) -> bool {
        self.is_editable()
            && !self.importing
            && self.selected_urls().next().is_some()
            && self.draft.folder_error().is_none()
    }

    fn selected_urls(&self) -> Box<dyn Iterator<Item = &str> + '_> {
        match &self.browser {
            Some(browser) => Box::new(browser.batch.selected()),
            None => Box::new(self.draft.preview().urls().iter().map(String::as_str)),
        }
    }

    fn filter_browser_links(&mut self, cx: &mut Context<Self>) {
        if let Some(review) = self.browser.as_mut() {
            let value = review.kind.read(cx).selected_value();
            let kind = LinkKind::CHOICES
                .iter()
                .find(|(_, label)| value.is_some_and(|value| value == label))
                .map_or(LinkKind::All, |(kind, _)| *kind);
            review.batch.filter(kind, &review.search.read(cx).value());
            review.page = 1;
            cx.notify();
        }
    }

    fn update_preview(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.draft.set_text(&self.input.read(cx).value());
        self.import_error = None;
        let preview = self.draft.preview();
        let text = preview
            .notes()
            .iter()
            .chain(preview.urls())
            .map(String::as_str)
            .collect::<Vec<_>>()
            .join("\n");
        self.preview
            .update(cx, |state, cx| state.set_value(text, window, cx));
        cx.notify();
    }

    fn browse(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let view = cx.entity().downgrade();
        let focus = self.folder.read(cx).focus_handle(cx);
        forms::pick_folder(
            "Choose download folder",
            focus,
            window,
            cx,
            move |path, window, cx| {
                if let (Some(path), Some(view)) = (path, view.upgrade()) {
                    view.update(cx, |this, cx| {
                        if this.is_editable() {
                            this.folder
                                .update(cx, |state, cx| state.set_value(path.clone(), window, cx));
                            this.draft.set_folder(path);
                            cx.notify();
                        }
                    });
                }
            },
        );
    }

    fn import(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if !self.is_editable() || self.importing {
            return;
        }
        self.import_error = None;
        self.importing = true;
        cx.notify();
        let receiver = cx.prompt_for_paths(PathPromptOptions {
            files: true,
            directories: false,
            multiple: false,
            prompt: Some("Import URL list".into()),
        });
        cx.spawn_in(window, async move |view, cx| {
            let text = match receiver.await {
                Ok(Ok(Some(paths))) => match paths.into_iter().next() {
                    Some(path) => Some(
                        cx.background_executor()
                            .spawn(async move { read_url_list(&path) })
                            .await,
                    ),
                    None => None,
                },
                Ok(Ok(None)) => None,
                _ => Some(Err("Could not open the file picker.")),
            };
            let _ = view.update_in(cx, |this, window, cx| {
                this.importing = false;
                match text {
                    Some(Ok(text)) => {
                        let mut current = this.input.read(cx).value().to_string();
                        if !current.is_empty() && !current.ends_with('\n') {
                            current.push('\n');
                        }
                        if current.len() + text.len() > MAX_BATCH_TEXT_BYTES {
                            this.import_error = Some("The combined URL list exceeds 1 MiB.");
                        } else {
                            current.push_str(&text);
                            this.input
                                .update(cx, |state, cx| state.set_value(current, window, cx));
                            this.update_preview(window, cx);
                        }
                    }
                    Some(Err(error)) => this.import_error = Some(error),
                    None => {}
                }
                this.input.update(cx, |state, cx| state.focus(window, cx));
                cx.notify();
            });
        })
        .detach();
    }

    fn submit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if !self.is_ready() {
            return;
        }
        let Some(root) = self.root.upgrade() else {
            return;
        };
        let queue_id = self
            .queue
            .read(cx)
            .selected_index(cx)
            .and_then(|index| index.row.checked_sub(1))
            .and_then(|ix| self.queues.get(ix))
            .map_or(0, |queue| queue.id);
        let options = AddOptions {
            category_id: category_choice_id(
                &self.categories,
                self.category.read(cx).selected_index(cx),
            ),
            queue_id,
            ..Default::default()
        };
        let preview = self.draft.preview();
        let requests: Vec<_> = self
            .selected_urls()
            .map(|url| (url.to_owned(), destination_path(self.draft.folder(), url)))
            .collect();
        let invalid_lines = preview.invalid_lines();
        let duplicates = preview.duplicates();
        if !root.read(cx).live {
            let added = requests.len();
            root.update(cx, |root, cx| {
                for (url, destination) in requests {
                    root.show_new_download(root.next_local_id(), url, destination, window, cx);
                }
                cx.notify();
            });
            self.summary =
                Some(daemon::BatchAddOutcome::with_added(added).summary(invalid_lines, duplicates));
            cx.notify();
            return;
        }

        self.submitting = true;
        cx.notify();
        let request = cx.background_spawn(async move { daemon::add_batch(requests, options) });
        cx.spawn_in(window, async move |view, cx| {
            let outcome = request.await;
            let summary = outcome.summary(invalid_lines, duplicates);
            let _ = cx.update(|window, cx| {
                let _ = view.update(cx, |this, cx| {
                    this.submitting = false;
                    this.summary = Some(summary.clone());
                    cx.notify();
                });
                let notification = if outcome.has_failures() {
                    Notification::warning(summary)
                } else {
                    Notification::success(summary)
                };
                window.push_notification(notification, cx);
            });
        })
        .detach();
    }

    fn render_manual_urls(&self, editable: bool, cx: &mut Context<Self>) -> Div {
        let preview = self.draft.preview();
        div()
            .flex()
            .flex_col()
            .gap_3()
            .child(components::field(
                "URLs and patterns",
                Textarea::new(&self.input)
                    .aria_label("URLs and patterns")
                    .readonly(!editable),
                None,
                cx,
            ))
            .child(
                div()
                    .flex()
                    .flex_wrap()
                    .items_center()
                    .justify_between()
                    .gap_2()
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(cx.theme().muted_foreground)
                            .child("One URL per line. Use [01-20] or [a-e]."),
                    )
                    .child(
                        components::button("batch-import")
                            .outline()
                            .caption("Import .txt…")
                            .disabled(!editable || self.importing)
                            .loading(self.importing)
                            .on_click(cx.listener(|this, _, window, cx| this.import(window, cx))),
                    ),
            )
            .when_some(self.import_error, |form, error| {
                form.child(
                    Text::Body
                        .style(div())
                        .text_color(cx.theme().danger)
                        .child(error),
                )
            })
            .child(
                div()
                    .debug_selector(|| "batch-preview".into())
                    .child(components::field(
                        &format!("Preview · {} ready", preview.urls().len()),
                        Textarea::new(&self.preview)
                            .aria_label("Expanded URLs and line validation")
                            .readonly(true),
                        None,
                        cx,
                    )),
            )
    }

    fn footer(&self, view: Entity<Self>, close: impl Fn(&mut Window, &mut App) + 'static) -> Div {
        let finished = self.summary.is_some();
        forms::download_footer(
            components::button("batch-close")
                .outline()
                .caption(if self.is_editable() {
                    "Cancel"
                } else {
                    "Close"
                })
                .on_click(move |_, window, cx| close(window, cx)),
            div().when(!finished, |footer| {
                footer.child(
                    div().debug_selector(|| "batch-submit".into()).child(
                        components::button("batch-submit")
                            .primary()
                            .caption(if self.submitting {
                                "Adding…"
                            } else {
                                "Add downloads"
                            })
                            .disabled(!self.is_ready())
                            .loading(self.submitting)
                            .on_click(move |_, window, cx| {
                                view.update(cx, |this, cx| this.submit(window, cx))
                            }),
                    ),
                )
            }),
        )
    }
}

impl Render for BatchAddDialog {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let editable = self.is_editable();
        let narrow = window.viewport_size().width < px(FORM_WIDTH);
        let folder_error = self.draft.folder_error().map(|error| error.message());
        div()
            .flex()
            .flex_col()
            .gap_3()
            .when_some(self.summary.clone(), |form, summary| {
                form.child(Text::Body.style(div()).child(summary))
            })
            .child(match &self.browser {
                Some(review) => review.render(editable, cx),
                None => self.render_manual_urls(editable, cx),
            })
            .child(components::field(
                "Save to",
                forms::destination_controls(
                    components::input("batch-folder", &self.folder)
                        .aria_label("Save to")
                        .disabled(!editable)
                        .w_full(),
                    components::button("batch-browse")
                        .outline()
                        .caption("Browse…")
                        .disabled(!editable)
                        .on_click(cx.listener(|this, _, window, cx| this.browse(window, cx))),
                    false,
                ),
                folder_error,
                cx,
            ))
            .child(
                div()
                    .flex()
                    .gap_2()
                    .when(narrow, |row| row.flex_col())
                    .child(
                        div().flex_1().min_w_0().child(components::field(
                            "Category",
                            components::select("batch-category", "Category", &self.category, cx)
                                .disabled(!editable),
                            None,
                            cx,
                        )),
                    )
                    .child(
                        div().flex_1().min_w_0().child(components::field(
                            "Queue",
                            components::select("batch-queue", "Queue", &self.queue, cx)
                                .disabled(!editable),
                            None,
                            cx,
                        )),
                    ),
            )
    }
}

struct BrowserReview {
    batch: BrowserBatch,
    kind: Entity<SelectState<SearchableVec<String>>>,
    search: Entity<InputState>,
    page: usize,
    _subscriptions: [Subscription; 2],
}

impl BrowserReview {
    fn new(batch: BrowserBatch, window: &mut Window, cx: &mut Context<BatchAddDialog>) -> Self {
        let kind = cx.new(|cx| {
            let labels = LinkKind::CHOICES
                .map(|(_, label)| label.to_owned())
                .to_vec();
            SelectState::new(
                SearchableVec::new(labels),
                Some(IndexPath::new(0)),
                window,
                cx,
            )
        });
        let search = forms::new_input(window, cx, "", "Filter URL");
        let subscriptions = [
            cx.subscribe(&kind, |dialog, _, event: &SelectEvent<_>, cx| {
                if matches!(event, SelectEvent::Confirm(_)) {
                    dialog.filter_browser_links(cx);
                }
            }),
            cx.subscribe(&search, |dialog, _, event: &InputEvent, cx| {
                if matches!(event, InputEvent::Change) {
                    dialog.filter_browser_links(cx);
                }
            }),
        ];
        Self {
            batch,
            kind,
            search,
            page: 1,
            _subscriptions: subscriptions,
        }
    }

    fn render(&self, editable: bool, cx: &mut Context<BatchAddDialog>) -> Div {
        const PAGE_SIZE: usize = 6;
        let matches: Vec<_> = self.batch.matching().collect();
        let selected = matches
            .iter()
            .filter(|url| self.batch.is_selected(url))
            .count();
        let pages = matches.len().div_ceil(PAGE_SIZE);
        div()
            .flex()
            .flex_col()
            .gap_2()
            .child(
                div()
                    .flex()
                    .gap_2()
                    .child(
                        div().w_40().child(
                            components::select("batch-file-type", "File type", &self.kind, cx)
                                .disabled(!editable),
                        ),
                    )
                    .child(
                        div().flex_1().min_w_0().child(
                            components::input("batch-link-search", &self.search)
                                .aria_label("Filter URL")
                                .disabled(!editable)
                                .w_full(),
                        ),
                    ),
            )
            .when(self.batch.truncated(), |review| {
                review.child(
                    Text::Help
                        .style(div())
                        .text_color(cx.theme().muted_foreground)
                        .child("Some page links exceeded the collection limits."),
                )
            })
            .child(
                Text::Help
                    .style(div())
                    .text_color(cx.theme().muted_foreground)
                    .child(if matches.is_empty() {
                        "No links match these filters.".to_owned()
                    } else {
                        format!("{selected} of {} matching links selected", matches.len())
                    }),
            )
            .children(
                matches
                    .into_iter()
                    .skip((self.page - 1) * PAGE_SIZE)
                    .take(PAGE_SIZE)
                    .map(|url| {
                        let label = SharedString::from(self.batch.label(url));
                        let checked = self.batch.is_selected(url);
                        let target = SharedString::from(url.to_owned());
                        Checkbox::new(label.clone())
                            .checked(checked)
                            .disabled(!editable)
                            .accessibility_label(label.clone())
                            .tooltip(label.clone())
                            .child(div().min_w_0().truncate().child(label))
                            .on_change(cx.listener(move |dialog, checked, _, cx| {
                                if let Some(review) = dialog.browser.as_mut() {
                                    review.batch.set_selected(&target, *checked);
                                    cx.notify();
                                }
                            }))
                    }),
            )
            .when(pages > 1, |review| {
                review.child(
                    Pagination::new("batch-link-pages")
                        .small()
                        .visible_pages(3)
                        .current_page(self.page)
                        .total_pages(pages)
                        .disabled(!editable)
                        .on_click(cx.listener(|dialog, page, _, cx| {
                            if let Some(review) = dialog.browser.as_mut() {
                                review.page = *page;
                                cx.notify();
                            }
                        })),
                )
            })
    }
}

fn read_url_list(path: &Path) -> Result<String, &'static str> {
    if !path
        .extension()
        .is_some_and(|extension| extension.eq_ignore_ascii_case("txt"))
    {
        return Err("Choose a .txt URL list.");
    }
    let file = File::open(path).map_err(|_| "Could not open the URL list.")?;
    let mut bytes = Vec::new();
    file.take((MAX_BATCH_TEXT_BYTES + 1) as u64)
        .read_to_end(&mut bytes)
        .map_err(|_| "Could not read the URL list.")?;
    if bytes.len() > MAX_BATCH_TEXT_BYTES {
        return Err("The URL list exceeds 1 MiB.");
    }
    let mut text = String::from_utf8(bytes).map_err(|_| "The URL list must use UTF-8 text.")?;
    if text.starts_with('\u{feff}') {
        text.remove(0);
    }
    Ok(text)
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::test::{TestQueryExt as _, TestWindowExt as _};
    use gpui_kit::{ClipboardItem, Modifiers, TestAppContext};

    #[gpui_kit::test]
    fn browser_batch_filters_links_and_submits_only_checked_matches(cx: &mut TestAppContext) {
        const SKIP: &str = "https://example.com/skip.MP4?token=1";
        const KEEP: &str = "https://example.com/keep[01-02].webm";
        const ARCHIVE: &str = "https://example.com/file.zip";
        let (root, cx) = crate::ui::add_root_window(cx);
        cx.update(|window, cx| {
            let bytes = serde_json::to_vec(&serde_json::json!({
                "urls": [SKIP, KEEP, ARCHIVE], "truncated": false,
            }))
            .unwrap();
            let batch = BrowserBatch::parse(&bytes).unwrap();
            root.update(cx, |root, cx| root.open_browser_batch(batch, window, cx));
            window.render_frame(cx);
            assert_eq!(window.find_by_label(SKIP).checked(), Some(true));
        });
        let file_type = cx.update(|window, _| window.find("batch-file-type").bounds().center());
        cx.simulate_click(file_type, Modifiers::none());
        cx.update(|window, cx| window.render_frame(cx));
        cx.simulate_keystrokes("down enter");
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert!(window.try_find_by_label(ARCHIVE).is_none());
        });
        let skip = cx.update(|window, _| window.find_by_label(SKIP).bounds().center());
        cx.simulate_click(skip, Modifiers::none());
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert_eq!(window.find_by_label(SKIP).checked(), Some(false));
        });
        let search = cx.update(|window, _| window.find_by_label("Filter URL").bounds().center());
        cx.simulate_click(search, Modifiers::none());
        cx.simulate_keystrokes("s k i p");
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert_eq!(window.find_by_label("Add downloads").disabled(), Some(true));
            assert!(window.try_find_by_label(KEEP).is_none());
        });
        cx.simulate_keystrokes("ctrl-a backspace");
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert_eq!(window.find_by_label(SKIP).checked(), Some(false));
        });
        let submit = cx.debug_bounds("batch-submit").unwrap();
        cx.simulate_click(submit.center(), Modifiers::none());
        root.read_with(cx, |root, _| {
            let rows = root.model.downloads.rows();
            assert!(rows.iter().any(|row| row.url == KEEP));
            assert!(!rows.iter().any(|row| row.url == SKIP || row.url == ARCHIVE));
        });
    }

    #[gpui_kit::test]
    fn batch_add_from_toolbar_previews_pasted_ranges_and_validation(cx: &mut TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        for selector in ["action-add", "open-batch-add"] {
            cx.update(|window, cx| window.render_frame(cx));
            let bounds = cx.debug_bounds(selector).unwrap();
            cx.simulate_click(bounds.center(), Modifiers::none());
        }
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert_eq!(window.find_by_label("Add downloads").disabled(), Some(true));
        });
        cx.write_to_clipboard(ClipboardItem::new_string(
            "https://example.com/[01-02].zip\ninvalid\nhttps://example.com/02.zip".into(),
        ));
        cx.simulate_keystrokes("ctrl-v");
        cx.update(|window, cx| {
            window.render_frame(cx);
            let preview = window.find_by_label("Expanded URLs and line validation");
            let value = preview.value().expect("preview has a readable value");
            assert!(value.contains("Line 2"));
            assert!(value.contains("Line 3"));
            assert!(value.contains("https://example.com/01.zip"));
            assert_eq!(value.matches("https://example.com/02.zip").count(), 1);
            assert_ne!(window.find_by_label("Add downloads").disabled(), Some(true));
        });

        let submit = cx.debug_bounds("batch-submit").unwrap();
        cx.simulate_click(submit.center(), Modifiers::none());
        root.read_with(cx, |root, _| {
            let rows = root.model.downloads.rows();
            assert!(
                rows.iter()
                    .any(|row| row.url == "https://example.com/01.zip")
            );
            assert_eq!(
                rows.iter()
                    .filter(|row| row.url == "https://example.com/02.zip")
                    .count(),
                1
            );
            assert!(!rows.iter().any(|row| row.url == "invalid"));
        });

        cx.simulate_keystrokes("escape");
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert!(!window.has_active_dialog(cx));
        });
        root.read_with(cx, |root, _| {
            assert!(root.model.downloads.dialogs.active.is_none())
        });
    }
}
