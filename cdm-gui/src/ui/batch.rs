//! Batch Add dialog. Parsing stays in the model and enqueueing uses daemon IPC.

use std::{fs::File, io::Read, path::Path};

use crate::{
    daemon,
    ipc::AddOptions,
    model::{
        Category, Dialog, Queue,
        batch::{BatchAddDraft, MAX_BATCH_TEXT_BYTES},
    },
};
use gpui_kit::component::{
    ActiveTheme as _, Disableable as _, IndexPath, WindowExt as _,
    button::ButtonVariants as _,
    input::{InputEvent, InputState, Textarea, TextareaState},
    notification::Notification,
    select::{SearchableVec, SelectState},
};
use gpui_kit::{
    App, Context, Div, Entity, Focusable as _, PathPromptOptions, Render, Subscription, WeakEntity,
    Window, div, prelude::*, px,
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
        let model = &self.model.downloads;
        let queues = model
            .queues()
            .iter()
            .filter(|queue| queue.id != 1)
            .cloned()
            .collect();
        let categories = model.categories().to_vec();
        let add = &model.dialogs.add;
        let folder = add.folder.clone();
        let root = cx.entity().downgrade();
        let view =
            cx.new(|cx| BatchAddDialog::new(root.clone(), folder, queues, categories, window, cx));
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
    _subscriptions: [Subscription; 2],
}

impl BatchAddDialog {
    fn new(
        root: WeakEntity<RootView>,
        folder: String,
        queues: Vec<Queue>,
        categories: Vec<Category>,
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
            _subscriptions: subscriptions,
        }
    }

    fn is_editable(&self) -> bool {
        !self.submitting && self.summary.is_none()
    }

    fn is_ready(&self) -> bool {
        self.is_editable()
            && !self.importing
            && !self.draft.preview().urls().is_empty()
            && self.draft.folder_error().is_none()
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
        let requests: Vec<_> = preview
            .urls()
            .iter()
            .map(|url| (url.clone(), destination_path(self.draft.folder(), url)))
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
        let preview = self.draft.preview();
        let narrow = window.viewport_size().width < px(FORM_WIDTH);
        let folder_error = self.draft.folder_error().map(|error| error.message());
        div()
            .flex()
            .flex_col()
            .gap_3()
            .when_some(self.summary.clone(), |form, summary| {
                form.child(Text::Body.style(div()).child(summary))
            })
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
