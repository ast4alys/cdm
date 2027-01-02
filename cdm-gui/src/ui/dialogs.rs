//! Add-download, details, browser-confirmation, and delete-file dialogs.
//!
//! The daemon/IPC/model layers stay authoritative; these views only render the
//! current model state and forward intent. Every dialog is mounted through
//! [`gpui_kit::component::WindowExt`] so GPUI Kit owns the focus trap, Escape
//! dismissal, backdrop handling, and focus restoration.
//!
//! Text fields are component [`Input`]s; caret, selection, IME, and clipboard
//! behavior belong to the component. The Add form keeps the C UI's validation,
//! advanced request options, clipboard paste, and reset-after-submit rules.

use super::components::ButtonLabel as _;
use std::path::Path;

use crate::ipc::{
    AddOptions, DownloadDetails, IpcClient, IpcError,
    browser::{BrowserMediaInfo, MediaSelection, OfferTrack},
};
use crate::model::{
    AddDownloadDraft, Dialog, DraftError, ManifestChoice, ManifestSource, is_http_url,
};
use gpui_kit::component::{
    ActiveTheme as _, Disableable as _, IconName, IndexPath, Sizable as _, StyledExt as _,
    WindowExt as _,
    button::ButtonVariants as _,
    checkbox::Checkbox,
    dialog::{DialogClose, DialogFooter},
    form::Field,
    h_flex,
    input::{InputEvent, InputState, TextareaState},
    label::Label,
    notification::Notification,
    scroll::ScrollableElement as _,
    select::{SearchableVec, Select, SelectEvent, SelectState},
    v_flex,
};
use gpui_kit::{
    App, Context, Div, Entity, FocusHandle, Focusable as _, Render, Stateful, Subscription,
    WeakEntity, Window, div, prelude::*, px,
};

use super::bandwidth::{BandwidthControl, Scope};
use super::components::format::{bytes as format_bytes, eta as format_eta};
use super::forms::{input_widget, new_input, normalize, sync_input};
use super::{RootView, components, forms, tokens::*};

const ADD_BODY_MAX_HEIGHT: f32 = 560.;
// Leave room for the header, a wrapping footer, and the window's frame.
const ADD_BODY_VIEWPORT_INSET: f32 = 168.;

/// `IPC_BROWSER_HAS_COOKIE` / `HAS_USER_AGENT` / `HAS_REFERER`.
pub(crate) const BROWSER_HAS_COOKIE: u32 = 1;
pub(crate) const BROWSER_HAS_USER_AGENT: u32 = 2;
pub(crate) const BROWSER_HAS_REFERER: u32 = 4;

/// `IPC_BROWSER_MEDIA_*` values.
pub(crate) const BROWSER_MEDIA_HLS: u32 = 1;
pub(crate) const BROWSER_MEDIA_DASH: u32 = 2;
pub(crate) const BROWSER_MEDIA_VIDEO: u32 = 3;

/// A minimal stand-in for `IpcBrowserOffer`, enough to render the confirmation
/// popup before the IPC client is wired in.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub(crate) struct BrowserOffer {
    pub offer_id: u32,
    pub url: String,
    pub filename: String,
    pub total_bytes: u64,
    pub context_flags: u32,
    pub media_kind: u32,
}

/// Editable state for the browser confirmation popup.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct BrowserConfirmState {
    pub offer: BrowserOffer,
    pub folder: String,
    pub error: Option<String>,
    pub duplicate: bool,
}

impl BrowserConfirmState {
    #[allow(dead_code)]
    pub(crate) fn new(offer: BrowserOffer, default_folder: impl Into<String>) -> Self {
        Self {
            offer,
            folder: default_folder.into(),
            error: None,
            duplicate: false,
        }
    }

    /// Returns the joined destination path, or the error shown under the form.
    pub(crate) fn validate(&self) -> Result<String, String> {
        if !is_http_url(&self.offer.url) {
            return Err("The download URL is not valid.".into());
        }
        crate::offer::join_path(&self.folder, &self.offer.filename)
    }
}

// ---------------------------------------------------------------------------
// Root view actions
// ---------------------------------------------------------------------------

impl RootView {
    pub(super) fn open_speed_limit(
        &mut self,
        id: u32,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let Some(details) = self
            .daemon
            .as_mut()
            .and_then(|daemon| daemon.details(id).ok().flatten())
        else {
            window.push_notification(Notification::error("Could not load the speed limit."), cx);
            return;
        };
        self.show_speed_limit(id, details.speed_limit_bps, window, cx);
    }

    fn show_speed_limit(&mut self, id: u32, cap: u64, window: &mut Window, cx: &mut Context<Self>) {
        let mut draft = crate::model::bandwidth::BandwidthLimit::from_bytes(cap);
        if cap == 0 {
            draft.amount = "0".into();
        }
        let root = cx.entity();
        let control = cx.new(|cx| BandwidthControl::new(&root, Scope::Job, &draft, window, cx));
        let amount = control.read(cx).amount_input();
        self.model.downloads.dialogs.job_speed = draft;
        let root = cx.entity().downgrade();
        window.open_dialog(cx, move |dialog, _, _| {
            let root = root.clone();

            dialog
                .centered()
                .w(px(440.))
                .px(px(FORM_INSET))
                .py(px(INSET))
                .title("Set speed limit")
                .child(control.clone())
                .footer(forms::download_footer(
                    components::button("speed-limit-cancel")
                        .ghost()
                        .caption("Cancel")
                        .on_click(|_, window, cx| window.close_dialog(cx)),
                    components::button("speed-limit-save")
                        .primary()
                        .caption("Save")
                        .on_click(move |_, window, cx| {
                            let Ok(Ok(cap)) = root.read_with(cx, |view, _| {
                                view.model
                                    .downloads
                                    .dialogs
                                    .job_speed
                                    .bytes_per_sec_with_max(i64::MAX as u64)
                            }) else {
                                return;
                            };
                            let saved = root
                                .update(cx, |view, _| {
                                    view.daemon
                                        .as_mut()
                                        .and_then(|daemon| daemon.set_speed_limit(id, cap).ok())
                                        .is_some_and(|result| result.is_ok())
                                })
                                .unwrap_or(false);
                            if saved {
                                window.close_dialog(cx);
                            } else {
                                window.push_notification(
                                    Notification::error("Could not save the speed limit."),
                                    cx,
                                );
                            }
                        }),
                ))
        });
        window.on_next_frame(move |window, cx| {
            amount.update(cx, |input, cx| input.focus(window, cx))
        });
    }

    pub(super) fn open_add_download_from_url(
        &mut self,
        url: &str,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.model.downloads.dialogs.add.url = url.trim().to_owned();
        self.open_add_download(window, cx);
    }

    /// Opens the Add-download dialog and focuses the URL field.
    pub(crate) fn open_add_download(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let default_folder = self.model.default_folder.clone();
        let add = &mut self.model.downloads.dialogs.add;
        if add.folder.is_empty() {
            add.folder = default_folder;
        }
        let draft = add.clone();
        self.model.downloads.dialogs.open(Dialog::AddDownload);
        self.dialog_error = None;

        let queues = self.model.downloads.queues().to_vec();
        let categories = self.model.downloads.categories().to_vec();
        let root = cx.entity();
        let weak = root.downgrade();
        let view =
            cx.new(|cx| AddDownloadDialog::new(root, &draft, queues, categories, window, cx));
        let url = view.read(cx).url.clone();
        window.open_dialog(cx, move |dialog, window, cx| {
            let weak = weak.clone();
            let cancel = weak.clone();
            let submit = view.clone();
            let body = view.clone();
            let submitting = weak
                .read_with(cx, |root, _| root.manifest_submission.is_some())
                .unwrap_or(false);
            let can_download = weak
                .read_with(cx, |root, _| {
                    let draft = &root.model.downloads.dialogs.add;
                    !draft.url.trim().is_empty()
                        && !matches!(
                            draft.current_manifest_choice(),
                            Some(ManifestChoice::Probing)
                        )
                })
                .unwrap_or(false);
            let border = cx.theme().border;
            let width =
                px(FORM_WIDTH).min((window.viewport_size().width - px(SECTION)).max(px(0.)));
            dialog
                .centered()
                .w(width)
                .p_0()
                .gap_0()
                .close_button(false)
                .title(
                    h_flex()
                        .justify_between()
                        .border_b_1()
                        .border_color(border)
                        .px(px(FORM_INSET))
                        .py(px(GAP))
                        .child(Text::Title.style(div()).child("New download"))
                        .child(div().size(px(CONTROL)).flex_none().child(
                            DialogClose::new().trigger(|button| {
                                button
                                    .ghost()
                                    .icon(IconName::Close)
                                    .with_size(px(CONTROL))
                                    .size_full()
                                    .accessibility_label("Close")
                            }),
                        )),
                )
                .content(move |content, window, _| {
                    let max_height = (window.viewport_size().height - px(ADD_BODY_VIEWPORT_INSET))
                        .clamp(px(0.), px(ADD_BODY_MAX_HEIGHT));
                    content.flex_none().px_0().child(
                        div()
                            .w_full()
                            .max_h(max_height)
                            .px(px(FORM_INSET))
                            .pt(px(LABEL_GAP))
                            .pb(px(INSET))
                            .when(!submitting, |form| form.child(body.clone()))
                            .when(submitting, |form| form.child("Checking selected tracks…"))
                            .overflow_y_scrollbar()
                            .id("add-form-scroll"),
                    )
                })
                .footer(
                    h_flex()
                        .flex_wrap()
                        .justify_between()
                        .gap(px(GAP))
                        .border_t_1()
                        .border_color(border)
                        .px(px(FORM_INSET))
                        .py(px(GAP))
                        .child(
                            div().debug_selector(|| "open-batch-add".into()).child(
                                components::button("open-batch-add")
                                    .ghost()
                                    .disabled(submitting)
                                    .caption("Batch Add…")
                                    .on_click({
                                        let weak = weak.clone();
                                        move |_, window, cx| {
                                            let Some(root) = weak.upgrade() else {
                                                return;
                                            };
                                            window.close_dialog(cx);
                                            root.update(cx, |root, cx| {
                                                root.open_batch_add(window, cx)
                                            });
                                        }
                                    }),
                            ),
                        )
                        .child(forms::download_footer(
                            div().debug_selector(|| "add-cancel".into()).child(
                                components::button("add-cancel")
                                    .outline()
                                    .caption("Cancel")
                                    .on_click(move |_, window, cx| {
                                        if let Some(root) = cancel.upgrade() {
                                            root.update(cx, |root, cx| root.close_add_download(cx));
                                        }
                                        window.close_dialog(cx);
                                    }),
                            ),
                            div().debug_selector(|| "add-download-submit".into()).child(
                                components::button("add-submit")
                                    .primary()
                                    .disabled(!can_download || submitting)
                                    .caption("Download")
                                    .on_click(move |_, window, cx| {
                                        submit.update(cx, |form, cx| form.submit(window, cx))
                                    }),
                            ),
                        )),
                )
                .on_close(move |_, _, cx| {
                    if let Some(root) = weak.upgrade() {
                        root.update(cx, |root, cx| root.close_add_download(cx));
                    }
                })
        });
        window.defer(cx, move |window, cx| {
            url.update(cx, |input, cx| input.focus(window, cx));
        });
        cx.notify();
    }

    pub(crate) fn close_add_download(&mut self, cx: &mut Context<Self>) {
        self.model.downloads.dialogs.close();
        self.model.downloads.dialogs.add.manifest_choice = None;
        self.manifest_submission = None;
        self.dialog_error = None;
        cx.notify();
    }

    /// Opens the browser confirmation dialog with a pending offer.
    #[allow(dead_code)]
    pub(crate) fn open_browser_confirm(
        &mut self,
        offer: BrowserOffer,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let default_folder = self.model.default_folder.clone();
        self.browser_confirm = Some(BrowserConfirmState::new(offer, default_folder));
        let state = self
            .browser_confirm
            .clone()
            .expect("browser confirm state was just set");
        let width = px(LEGACY_CONFIRM_WIDTH);
        let root = cx.entity();
        let weak = root.downgrade();
        let view = cx.new(|cx| BrowserConfirmDialog::new(root, &state, window, cx));
        window.open_dialog(cx, move |dialog, _, _| {
            let weak = weak.clone();
            let weak_submit = weak.clone();
            dialog
                .title("Browser download")
                .w(width)
                .child(view.clone())
                .footer(
                    DialogFooter::new()
                        .child(
                            div().debug_selector(|| "browser-cancel".to_string()).child(
                                components::button("browser-cancel")
                                    .caption("Cancel")
                                    .on_click({
                                        let weak = weak.clone();
                                        move |_, window, cx| {
                                            if let Some(root) = weak.upgrade() {
                                                root.update(cx, |root, cx| {
                                                    root.close_browser_confirm(cx)
                                                });
                                            }
                                            window.close_dialog(cx);
                                        }
                                    }),
                            ),
                        )
                        .child(
                            div()
                                .debug_selector(|| "browser-confirm-submit".to_string())
                                .child(
                                    components::button("browser-submit")
                                        .caption("Download")
                                        .primary()
                                        .on_click(move |_, window, cx| {
                                            if let Some(root) = weak_submit.upgrade() {
                                                root.update(cx, |root, cx| {
                                                    root.submit_browser_confirm(window, cx)
                                                });
                                            }
                                        }),
                                ),
                        ),
                )
                .on_close(move |_, _, cx| {
                    if let Some(root) = weak.upgrade() {
                        root.update(cx, |root, cx| root.close_browser_confirm(cx));
                    }
                })
        });
        cx.notify();
    }

    pub(crate) fn close_browser_confirm(&mut self, cx: &mut Context<Self>) {
        self.browser_confirm = None;
        cx.notify();
    }

    /// Confirms the offer through the daemon, or locally in preview mode.
    pub(crate) fn submit_browser_confirm(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(state) = self.browser_confirm.as_ref() else {
            return;
        };
        let (url, dest_path) = match state.validate() {
            Ok(dest_path) => (state.offer.url.clone(), dest_path),
            Err(message) => {
                if let Some(state) = self.browser_confirm.as_mut() {
                    state.error = Some(message);
                }
                cx.notify();
                return;
            }
        };

        let outcome = self
            .daemon
            .as_mut()
            .map(|daemon| daemon.add_download(&url, &dest_path, &AddOptions::default(), false));
        match outcome {
            Some(Ok(outcome)) if outcome.is_duplicate() => {
                if let Some(state) = self.browser_confirm.as_mut() {
                    state.duplicate = true;
                }
            }
            Some(Ok(outcome)) if outcome.result.is_ok() => {
                if outcome.id != 0 {
                    self.show_new_download(outcome.id, url, dest_path, window, cx);
                }
                self.browser_confirm = None;
                window.close_dialog(cx);
            }
            Some(Ok(_)) => {
                if let Some(state) = self.browser_confirm.as_mut() {
                    state.error = Some("The daemon rejected the download.".to_string());
                }
            }
            Some(Err(_)) => {
                self.model.connected = false;
                if let Some(state) = self.browser_confirm.as_mut() {
                    state.error = Some("Could not reach the daemon.".to_string());
                }
            }
            None if self.live => {
                if let Some(state) = self.browser_confirm.as_mut() {
                    state.error = Some("Could not reach the daemon.".to_string());
                }
            }
            None => {
                let id = self.next_local_id();
                self.show_new_download(id, url, dest_path, window, cx);
                self.browser_confirm = None;
                window.close_dialog(cx);
            }
        }
        cx.notify();
    }

    pub(super) fn next_local_id(&self) -> u32 {
        self.model
            .downloads
            .rows()
            .iter()
            .map(|row| row.id)
            .max()
            .unwrap_or(0)
            .saturating_add(1)
    }

    pub(super) fn open_bulk_remove(
        &mut self,
        ids: Vec<u32>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let ids: Vec<_> = ids
            .into_iter()
            .filter(|&id| self.bulk_enabled(id, super::commands::RowCommand::Remove))
            .collect();
        if ids.is_empty() {
            return;
        }
        let count = ids.len();
        let title = if count == 1 {
            "Remove 1 download?".to_owned()
        } else {
            format!("Remove {count} downloads?")
        };
        let delete_files = cx.new(|_| false);
        let weak = cx.entity().downgrade();
        window.open_dialog(cx, move |dialog, _, cx| {
            let checked = *delete_files.read(cx);
            let checkbox_state = delete_files.clone();
            let weak = weak.clone();
            let ids = ids.clone();
            dialog
                .title(title.clone())
                .child(
                    gpui_kit::component::checkbox::Checkbox::new("delete-completed-files")
                        .label("Also move completed files to Trash or Recycle Bin")
                        .checked(checked)
                        .on_change(move |checked, window, cx| {
                            checkbox_state.update(cx, |state, _| *state = *checked);
                            window.refresh();
                        }),
                )
                .footer(
                    DialogFooter::new()
                        .child(
                            components::button("cancel-bulk-remove")
                                .caption("Cancel")
                                .on_click(|_, window, cx| window.close_dialog(cx)),
                        )
                        .child(
                            components::button("confirm-bulk-remove")
                                .danger()
                                .caption("Remove")
                                .on_click(move |_, window, cx| {
                                    if let Some(root) = weak.upgrade() {
                                        root.update(cx, |root, cx| {
                                            root.confirm_bulk_remove(&ids, checked, window, cx)
                                        });
                                    }
                                    window.close_dialog(cx);
                                }),
                        ),
                )
        });
    }

    fn confirm_bulk_remove(
        &mut self,
        ids: &[u32],
        delete_files: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let requests: Vec<_> = ids
            .iter()
            .copied()
            .filter_map(|id| {
                let row = self.model.downloads.row(id)?;
                self.bulk_enabled(id, super::commands::RowCommand::Remove)
                    .then_some((id, delete_files && row.status.is_done()))
            })
            .collect();
        let (files, list): (Vec<_>, Vec<_>) = requests.into_iter().partition(|&(_, file)| file);
        let ids: Vec<_> = list.into_iter().map(|(id, _)| id).collect();
        self.defer_list_removals(&ids, window, cx);
        self.commit_removals(files, window, cx);
    }

    pub(super) fn defer_list_removals(
        &mut self,
        ids: &[u32],
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if ids.is_empty() {
            return;
        }
        let generation = self.model.downloads.defer_removals(ids);
        cx.notify();
        cx.spawn_in(window, async move |root, cx| {
            cx.background_executor()
                .timer(std::time::Duration::from_secs(6))
                .await;
            let _ = cx.update(|window, cx| {
                let _ = root.update(cx, |root, cx| {
                    let ids = root.model.downloads.take_removals(generation);
                    root.commit_removals(
                        ids.into_iter().map(|id| (id, false)).collect(),
                        window,
                        cx,
                    );
                    cx.notify();
                });
            });
        })
        .detach();
    }

    fn commit_removals(
        &mut self,
        requests: Vec<(u32, bool)>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if requests.is_empty() {
            return;
        }
        if !self.live {
            for (id, _) in requests {
                self.model.downloads.remove_row(id);
            }
            cx.notify();
            return;
        }
        let request = cx.background_spawn(async move {
            let removed: std::collections::HashSet<_> = crate::daemon::remove_downloads(&requests)
                .into_iter()
                .collect();
            let failed = requests
                .into_iter()
                .filter(|(id, _)| !removed.contains(id))
                .collect::<Vec<_>>();
            (removed, failed)
        });
        cx.spawn_in(window, async move |root, cx| {
            let (removed, failed) = request.await;
            let _ = cx.update(|window, cx| {
                let _ = root.update(cx, |root, cx| {
                    for id in removed {
                        root.model.downloads.remove_row(id);
                    }
                    for &(id, _) in &failed {
                        root.model.downloads.removal_failed(id);
                    }
                    if failed.first().is_some_and(|(_, trash)| *trash) {
                        let ids = failed.into_iter().map(|(id, _)| id).collect();
                        root.confirm_list_only(ids, window, cx);
                    } else if !failed.is_empty() {
                        window.push_notification(
                            Notification::error(format!(
                                "Could not remove {} downloads.",
                                failed.len()
                            )),
                            cx,
                        );
                    }
                    cx.notify();
                });
            });
        })
        .detach();
    }

    /// Opens the "delete file" confirmation for a row. The commit action is a
    /// danger button and the title names the object being deleted.
    pub(crate) fn open_delete_confirm(
        &mut self,
        id: u32,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let Some(path) = self
            .model
            .downloads
            .row(id)
            .filter(|row| row.status.is_done())
            .map(|row| row.dest_path.clone())
        else {
            return;
        };
        let dialogs = &mut self.model.downloads.dialogs;
        dialogs.delete_confirm_path.clone_from(&path);
        dialogs.open(Dialog::DeleteConfirm);
        self.delete_confirm_id = Some(id);

        let filename = path
            .rsplit(['/', '\\'])
            .next()
            .filter(|name| !name.is_empty())
            .unwrap_or(&path)
            .to_string();
        let weak = cx.entity().downgrade();
        let weak_ok = weak.clone();
        window.open_alert_dialog(cx, move |alert, _, _| {
            let weak_ok = weak_ok.clone();
            let weak_close = weak_ok.clone();
            alert
                .icon(IconName::TriangleAlert)
                .title(format!("Delete \"{filename}\"?"))
                .description(
                    "Move the downloaded file to Trash or Recycle Bin and remove it from the list.",
                )
                .ok_text("Move to Trash")
                .ok_variant(gpui_kit::component::button::ButtonVariant::Danger)
                .show_cancel(true)
                .on_ok(move |_, window, cx| {
                    if let Some(root) = weak_ok.upgrade() {
                        root.update(cx, |root, cx| root.confirm_delete_file(window, cx));
                    }
                    true
                })
                .on_close(move |_, _, cx| {
                    if let Some(root) = weak_close.upgrade() {
                        root.update(cx, |root, cx| root.cancel_delete_confirm(cx));
                    }
                })
        });
        cx.notify();
    }

    /// Shows the row plus the daemon's persisted request options
    /// (`MSG_GET_DETAILS_V2`).
    pub(crate) fn show_details(&mut self, id: u32, window: &mut Window, cx: &mut Context<Self>) {
        self.details = None;
        self.model.downloads.dialogs.open_details(id);
        self.load_details(id);
        let row = self.model.downloads.row(id).cloned();
        let details = self.details.clone();
        let cx_root = cx.entity().downgrade();
        let mirrors = cx.new(|cx| DetailsMirrors {
            root: cx_root.clone(),
            id,
            rows: details.as_ref().and_then(|details| details.mirrors.clone()),
            input: new_input(window, cx, "", "https://mirror.example.com/file.zip"),
            error: None,
        });
        let weak = cx.entity().downgrade();
        let weak_close = weak.clone();
        window.open_dialog(cx, move |dialog, window, cx| {
            let weak_close = weak_close.clone();
            let weak_button = weak.clone();
            dialog
                .title("Download details")
                .w(px(DETAILS_WIDTH).min((window.viewport_size().width - px(SECTION)).max(px(0.))))
                .child(
                    div()
                        .id("download-details-scroll")
                        .max_h((window.viewport_size().height - px(TOOLBAR * 3.)).max(px(0.)))
                        .overflow_y_scroll()
                        .child(details_body(row.as_ref(), details.as_ref(), cx))
                        .child(mirrors.clone()),
                )
                .footer(
                    DialogFooter::new().child(
                        components::button("details-close")
                            .caption("Close")
                            .on_click(move |_, window, cx| {
                                if let Some(root) = weak_button.upgrade() {
                                    root.update(cx, |root, cx| root.close_details(cx));
                                }
                                window.close_dialog(cx);
                            }),
                    ),
                )
                .on_close(move |_, _, cx| {
                    if let Some(root) = weak_close.upgrade() {
                        root.update(cx, |root, cx| root.close_details(cx));
                    }
                })
        });
        cx.notify();
    }

    pub(crate) fn close_details(&mut self, cx: &mut Context<Self>) {
        self.model.downloads.dialogs.close();
        self.model.downloads.dialogs.details_id = None;
        self.details = None;
        cx.notify();
    }

    pub(crate) fn cancel_delete_confirm(&mut self, cx: &mut Context<Self>) {
        self.delete_confirm_id = None;
        let dialogs = &mut self.model.downloads.dialogs;
        dialogs.delete_confirm_path.clear();
        dialogs.close();
        cx.notify();
    }

    /// Removes the row and its file. The daemon's removal event also drops the
    /// row; applying it locally keeps the preview UI responsive.
    fn confirm_delete_file(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let id = self.delete_confirm_id.take();
        let dialogs = &mut self.model.downloads.dialogs;
        dialogs.delete_confirm_path.clear();
        dialogs.close();
        if let Some(id) = id {
            self.commit_removals(vec![(id, true)], window, cx);
        }
        cx.notify();
    }

    fn confirm_list_only(&self, ids: Vec<u32>, window: &mut Window, cx: &mut Context<Self>) {
        let weak = cx.entity().downgrade();
        let title = if ids.len() == 1 {
            "Remove the list entry only?".to_string()
        } else {
            format!("Remove {} list entries only?", ids.len())
        };
        window.open_alert_dialog(cx, move |alert, _, _| {
            let weak = weak.clone();
            let ids = ids.clone();
            alert.title(title.clone())
                .description("Moving the files to Trash or Recycle Bin failed. Cancel to keep the entries and retry, or remove them from the list.")
                .ok_text("Remove from list").show_cancel(true)
                .on_ok(move |_, window, cx| {
                    if let Some(root) = weak.upgrade() {
                        root.update(cx, |root, cx| root.defer_list_removals(&ids, window, cx));
                    }
                    true
                })
        });
    }
}

// ---------------------------------------------------------------------------
// Add-download dialog
// ---------------------------------------------------------------------------

/// Per-field identity for mirroring the component inputs into the draft.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum AddField {
    Url,
    Folder,
    Username,
    Password,
    Cookie,
    Referrer,
    Headers,
    Sha256,
}

impl AddField {
    fn capacity(self) -> usize {
        match self {
            Self::Url | Self::Referrer => 2048,
            Self::Folder | Self::Cookie => 1024,
            Self::Username => 127,
            Self::Password => 255,
            Self::Headers => 4096,
            Self::Sha256 => usize::MAX,
        }
    }

    fn value_mut(self, draft: &mut AddDownloadDraft) -> &mut String {
        match self {
            Self::Url => &mut draft.url,
            Self::Folder => &mut draft.folder,
            Self::Username => &mut draft.username,
            Self::Password => &mut draft.password,
            Self::Cookie => &mut draft.cookie,
            Self::Referrer => &mut draft.referrer,
            Self::Headers => &mut draft.headers,
            Self::Sha256 => &mut draft.sha256,
        }
    }
}

pub(super) fn category_choices<T: 'static>(
    categories: &[crate::model::Category],
    selected: u32,
    window: &mut Window,
    cx: &mut Context<T>,
) -> Entity<SelectState<SearchableVec<String>>> {
    let choices: Vec<_> = std::iter::once("Automatic".to_owned())
        .chain(categories.iter().map(|category| category.name.clone()))
        .collect();
    let index = categories
        .iter()
        .position(|category| category.id == selected)
        .map_or(0, |index| index + 1);
    cx.new(|cx| {
        SelectState::new(
            SearchableVec::new(choices),
            Some(IndexPath::new(index)),
            window,
            cx,
        )
    })
}

pub(super) fn category_choice_id(
    categories: &[crate::model::Category],
    index: Option<IndexPath>,
) -> u32 {
    index
        .and_then(|index| index.row.checked_sub(1))
        .and_then(|index| categories.get(index))
        .map_or(0, |category| category.id)
}

struct AddDownloadDialog {
    root: WeakEntity<RootView>,
    url: Entity<InputState>,
    folder: Entity<InputState>,
    username: Entity<InputState>,
    password: Entity<InputState>,
    cookie: Entity<InputState>,
    referrer: Entity<InputState>,
    headers: Entity<InputState>,
    sha256: Entity<InputState>,
    mirrors: Entity<TextareaState>,
    speed: Entity<BandwidthControl>,
    queue_rows: Vec<crate::model::Queue>,
    queue: Entity<SelectState<SearchableVec<String>>>,
    category: Entity<SelectState<SearchableVec<String>>>,
    auth_expanded: bool,
    browse_focus: FocusHandle,
    manifest_probe: Option<(ManifestSource, ManifestProbe)>,
    _manifest_probe_task: Option<gpui_kit::Task<()>>,
    _subscriptions: Vec<Subscription>,
    _root_subscription: Subscription,
}

enum ManifestProbe {
    Loading,
    Ready(Vec<ManifestTrackField>),
    Failed(String),
}

struct ManifestTrackField {
    label: &'static str,
    id: &'static str,
    select: Entity<SelectState<SearchableVec<String>>>,
    _subscription: Subscription,
}

fn manifest_track_label(track: &OfferTrack) -> String {
    let mut parts = vec![];
    if track.height != 0 {
        parts.push(format!("{}p", track.height));
    } else if !track.language.is_empty() && track.bandwidth != 0 {
        parts.push(track.language.clone());
    } else if track.bandwidth == 0 {
        parts.push(track.label.clone());
        if !track.language.is_empty() && track.language != track.label {
            parts.push(track.language.clone());
        }
    }
    if track.bandwidth != 0 {
        let rate = track.bandwidth as f64;
        parts.push(if track.bandwidth >= 1_000_000 {
            format!("{:.1} Mbps", rate / 1_000_000.)
        } else if track.bandwidth >= 1_000 {
            format!("{:.1} kbps", rate / 1_000.)
        } else {
            format!("{} bps", track.bandwidth)
        });
    }
    if !track.codecs.is_empty() {
        parts.push(track.codecs.clone());
    }
    if parts.is_empty() {
        track.label.clone()
    } else {
        parts.join(" · ")
    }
}

impl AddDownloadDialog {
    fn new(
        root: Entity<RootView>,
        draft: &AddDownloadDraft,
        queues: Vec<crate::model::Queue>,
        categories: Vec<crate::model::Category>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let mut queue_items = queues
            .iter()
            .map(|queue| queue.name.clone())
            .collect::<Vec<_>>();
        if queue_items.is_empty() {
            queue_items.push("Default queue".to_string());
        }
        let selected = queues
            .iter()
            .position(|queue| queue.id == draft.queue_id.max(1))
            .or_else(|| (draft.queue_id == 0 && queues.is_empty()).then_some(0))
            .unwrap_or(0);
        let queue = cx.new(|cx| {
            SelectState::new(
                SearchableVec::new(queue_items),
                Some(IndexPath::new(selected)),
                window,
                cx,
            )
        });
        let root_subscription = cx.observe_in(&root, window, |this, root, window, cx| {
            let model = &root.read(cx).model.downloads;
            if model.queues() != this.queue_rows {
                this.queue_rows = model.queues().to_vec();
                let id = model.dialogs.add.queue_id.max(1);
                let index = this.queue_rows.iter().position(|q| q.id == id);
                let mut labels = this
                    .queue_rows
                    .iter()
                    .map(|q| q.name.clone())
                    .collect::<Vec<_>>();
                if labels.is_empty() {
                    labels.push("Default queue".into());
                }
                this.queue.update(cx, |state, cx| {
                    state.set_items(SearchableVec::new(labels), window, cx);
                    state.set_selected_index(index.map(IndexPath::new), window, cx);
                });
            }
            cx.notify();
        });

        let mut subscriptions = Vec::new();
        let url = new_input(window, cx, &draft.url, "https://example.com/file.zip");
        let folder = new_input(window, cx, &draft.folder, "/home/user/Downloads");
        let username = new_input(window, cx, &draft.username, "");
        let password = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(draft.password.clone())
                .masked(true)
        });
        let cookie = new_input(window, cx, &draft.cookie, "session=…");
        let referrer = new_input(window, cx, &draft.referrer, "https://example.com/page");
        let headers = new_input(window, cx, &draft.headers, "Authorization: Bearer …");
        let sha256 = new_input(window, cx, &draft.sha256, "MD5, SHA-1, SHA-256 or SHA-512");
        let mirrors = cx.new(|cx| {
            TextareaState::new(window, cx)
                .rows(2)
                .default_value(draft.mirrors.clone())
                .placeholder("https://mirror.example.com/file.zip")
        });
        subscriptions.push(
            cx.subscribe(&mirrors, |this, input, event: &InputEvent, cx| {
                if matches!(event, InputEvent::Change) {
                    let value = input.read(cx).value().to_string();
                    let _ = this.root.update(cx, |root, cx| {
                        root.model.downloads.dialogs.add.mirrors = value;
                        cx.notify();
                    });
                }
            }),
        );
        let speed = cx.new(|cx| {
            BandwidthControl::new(&root, Scope::Download, &draft.speed_limit, window, cx)
        });

        bind_input(cx, window, &url, AddField::Url, &mut subscriptions);
        bind_input(cx, window, &folder, AddField::Folder, &mut subscriptions);
        bind_input(
            cx,
            window,
            &username,
            AddField::Username,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &password,
            AddField::Password,
            &mut subscriptions,
        );
        bind_input(cx, window, &cookie, AddField::Cookie, &mut subscriptions);
        bind_input(
            cx,
            window,
            &referrer,
            AddField::Referrer,
            &mut subscriptions,
        );
        bind_input(cx, window, &headers, AddField::Headers, &mut subscriptions);
        bind_input(cx, window, &sha256, AddField::Sha256, &mut subscriptions);
        subscriptions.push(cx.subscribe(
            &queue,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if let SelectEvent::Confirm(Some(name)) = event {
                    this.set_queue(name.clone(), cx);
                }
            },
        ));

        let category = category_choices(&categories, draft.category_id, window, cx);
        subscriptions.push(cx.subscribe(
            &category,
            move |this, select, event: &SelectEvent<SearchableVec<String>>, cx| {
                if matches!(event, SelectEvent::Confirm(Some(_))) {
                    let id = category_choice_id(&categories, select.read(cx).selected_index(cx));
                    let _ = this.root.update(cx, |root, cx| {
                        root.model.downloads.dialogs.add.category_id = id;
                        cx.notify();
                    });
                }
            },
        ));

        Self {
            root: root.downgrade(),
            url,
            folder,
            username,
            password,
            cookie,
            referrer,
            headers,
            sha256,
            mirrors,
            speed,
            queue_rows: queues,
            queue,
            category,
            auth_expanded: false,
            browse_focus: cx.focus_handle(),
            manifest_probe: None,
            _manifest_probe_task: None,
            _subscriptions: subscriptions,
            _root_subscription: root_subscription,
        }
    }

    fn probe_manifest(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(root) = self.root.upgrade() else {
            return;
        };
        let Some(source) = root.read(cx).model.downloads.dialogs.add.manifest_source() else {
            return;
        };
        if matches!(&self.manifest_probe, Some((active, ManifestProbe::Loading)) if *active == source)
        {
            return;
        }
        root.update(cx, |root, cx| {
            root.model.downloads.dialogs.add.manifest_choice =
                Some((source.clone(), ManifestChoice::Probing));
            root.dialog_error = None;
            cx.notify();
        });
        self.manifest_probe = Some((source.clone(), ManifestProbe::Loading));
        cx.notify();
        let probe = cx.background_spawn({
            let source = source.clone();
            async move {
                IpcClient::connect_for_manifest()?.probe_manifest(&source.url, &source.options)
            }
        });
        self._manifest_probe_task = Some(cx.spawn_in(window, async move |view, cx| {
            let reply = probe.await;
            let _ = view.update_in(cx, |view, window, cx| {
                view.apply_manifest_probe(source, reply, window, cx);
            });
        }));
    }

    fn apply_manifest_probe(
        &mut self,
        source: ManifestSource,
        reply: Result<BrowserMediaInfo, IpcError>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let Some(root) = self.root.upgrade() else {
            return;
        };
        let dialogs = &root.read(cx).model.downloads.dialogs;
        if !dialogs.is_open(Dialog::AddDownload) {
            return;
        }
        let current = dialogs.add.manifest_source();
        if current.as_ref() != Some(&source) {
            if matches!(&self.manifest_probe, Some((active, ManifestProbe::Loading)) if *active == source)
            {
                self.manifest_probe = None;
                root.update(cx, |root, cx| {
                    let choice = &mut root.model.downloads.dialogs.add.manifest_choice;
                    if matches!(choice, Some((active, ManifestChoice::Probing)) if *active == source) {
                        *choice = None;
                        cx.notify();
                    }
                });
                cx.notify();
            }
            return;
        }
        if !matches!(&self.manifest_probe, Some((active, ManifestProbe::Loading)) if *active == source)
        {
            return;
        }
        let state = match reply {
            Ok(info) if matches!(info.status.as_str(), "ready" | "automatic") => {
                let mut fields = Vec::new();
                for (index, (id, label, automatic, tracks)) in [
                    ("add-video-track", "Video", "Automatic", info.variants),
                    ("add-audio-track", "Audio", "Default audio", info.audio),
                    (
                        "add-subtitle-track",
                        "Subtitles",
                        "No subtitles",
                        info.subtitles,
                    ),
                ]
                .into_iter()
                .enumerate()
                {
                    let tracks = crate::offer::track_choices(&tracks, Some(automatic));
                    if tracks.len() < 2 {
                        continue;
                    }
                    let labels = tracks.iter().map(manifest_track_label).collect::<Vec<_>>();
                    let select = cx.new(|cx| {
                        SelectState::new(
                            SearchableVec::new(labels),
                            Some(IndexPath::new(0)),
                            window,
                            cx,
                        )
                    });
                    let subscription = cx.subscribe(
                        &select,
                        move |view, select, event: &SelectEvent<SearchableVec<String>>, cx| {
                            if matches!(event, SelectEvent::Confirm(_))
                                && let Some(track) = select
                                    .read(cx)
                                    .selected_index(cx)
                                    .and_then(|row| tracks.get(row.row))
                                && let Some(root) = view.root.upgrade()
                            {
                                root.update(cx, |root, cx| {
                                    let draft = &mut root.model.downloads.dialogs.add;
                                    let current = draft.manifest_source();
                                    if let Some((source, ManifestChoice::Selected(selection))) =
                                        draft.manifest_choice.as_mut()
                                        && current.as_ref() == Some(source)
                                    {
                                        match index {
                                            0 => selection.video.clone_from(&track.id),
                                            1 => selection.audio.clone_from(&track.id),
                                            _ => selection.subtitle.clone_from(&track.id),
                                        }
                                        root.dialog_error = None;
                                        cx.notify();
                                    }
                                });
                            }
                        },
                    );
                    fields.push(ManifestTrackField {
                        label,
                        id,
                        select,
                        _subscription: subscription,
                    });
                }
                ManifestProbe::Ready(fields)
            }
            Err(IpcError::Protocol(message)) => ManifestProbe::Failed(message),
            _ => ManifestProbe::Failed(
                "Could not probe the manifest. Check the daemon connection and try again.".into(),
            ),
        };
        root.update(cx, |root, cx| {
            root.model.downloads.dialogs.add.manifest_choice =
                matches!(state, ManifestProbe::Ready(_)).then(|| {
                    (
                        source.clone(),
                        ManifestChoice::Selected(MediaSelection::default()),
                    )
                });
            cx.notify();
        });
        self.manifest_probe = Some((source, state));
        cx.notify();
    }

    fn manifest_fields(&self, source: &ManifestSource, cx: &mut Context<Self>) -> Div {
        let state = self
            .manifest_probe
            .as_ref()
            .filter(|(active, _)| active == source)
            .map(|(_, state)| state);
        let loading = matches!(state, Some(ManifestProbe::Loading));
        let caption = if loading {
            "Probing manifest…"
        } else if state.is_some() {
            "Probe again"
        } else {
            "Probe tracks"
        };
        let section = v_flex().items_start().gap(px(GAP)).child(
            div().debug_selector(|| "add-probe-manifest".into()).child(
                components::button("add-probe-manifest")
                    .outline()
                    .small()
                    .caption(caption)
                    .disabled(loading)
                    .on_click(cx.listener(|view, _, window, cx| view.probe_manifest(window, cx))),
            ),
        );
        match state {
            Some(ManifestProbe::Ready(fields)) if fields.is_empty() => section.child(
                Text::Help
                    .style(div())
                    .text_color(cx.theme().muted_foreground)
                    .child("CDM will use the available stream."),
            ),
            Some(ManifestProbe::Ready(fields)) => section.children(fields.iter().map(|field| {
                components::field(
                    field.label,
                    Select::new(&field.select)
                        .id(field.id)
                        .accessibility_label(field.label)
                        .small()
                        .w_full(),
                    None,
                    cx,
                )
                .w_full()
            })),
            Some(ManifestProbe::Failed(message)) => section.child(
                Text::Help
                    .style(div())
                    .text_color(cx.theme().danger)
                    .child(message.clone()),
            ),
            _ => section,
        }
    }

    fn changed(
        &mut self,
        field: AddField,
        input: &Entity<InputState>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let value = input.read(cx).value().to_string();
        let value = normalize(false, field.capacity(), &value);
        if value != input.read(cx).value() {
            input.update(cx, |state, cx| state.set_value(value.clone(), window, cx));
        }
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                *field.value_mut(&mut root.model.downloads.dialogs.add) = value;
                if field == AddField::Folder {
                    root.model.downloads.dialogs.add.folder_explicit = true;
                }
                cx.notify();
            });
        }
    }

    fn set_queue(&mut self, name: String, cx: &mut Context<Self>) {
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                let queue_id = self
                    .queue_rows
                    .iter()
                    .find(|q| q.name == name)
                    .map_or(0, |q| q.id);
                root.model.downloads.dialogs.add.queue_id = queue_id;
                cx.notify();
            });
        }
    }

    fn paste_url(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(text) = cx.read_from_clipboard().and_then(|item| item.text()) else {
            return;
        };
        let text = text.trim();
        if text.is_empty() {
            return;
        }
        self.url.update(cx, |input, cx| {
            input.replace_all(text.to_owned(), window, cx);
            input.focus(window, cx);
        });
    }

    fn pick_folder(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(root) = self.root.upgrade() else {
            return;
        };
        root.update(cx, |root, cx| {
            root.pick_add_folder(self.browse_focus.clone(), window, cx)
        });
    }

    fn submit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(root) = self.root.upgrade() {
            let error = root.read(cx).model.downloads.dialogs.add.validate().err();
            let target = match error {
                Some(DraftError::MissingUrl | DraftError::InvalidUrl) => Some(&self.url),
                Some(DraftError::MissingFolder | DraftError::InvalidFolder) => Some(&self.folder),
                Some(DraftError::InvalidChecksum) => Some(&self.sha256),
                _ => None,
            };
            root.update(cx, |root, cx| root.submit_add_download(window, cx));
            if let Some(target) = target {
                target.update(cx, |input, cx| input.focus(window, cx));
            }
        }
    }

    fn submit_from_input(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self
            .root
            .upgrade()
            .is_some_and(|root| root.read(cx).model.downloads.dialogs.add.validate().is_ok())
        {
            self.submit(window, cx);
        }
    }

    fn advanced_options(
        &self,
        draft: &AddDownloadDraft,
        mirror_error: Option<DraftError>,
        cx: &mut Context<Self>,
    ) -> Stateful<Div> {
        let group = || v_flex().gap(px(GAP));
        let heading = |label| Text::Section.style(div()).child(label);
        let field = |label: &str, id: &'static str, state: &Entity<InputState>| {
            components::field(
                label,
                div().debug_selector(move || id.to_string()).w_full().child(
                    components::input(id, state)
                        .aria_label(label.to_owned())
                        .w_full(),
                ),
                None,
                cx,
            )
        };

        v_flex()
            .id("add-advanced-options")
            .gap(px(INSET))
            .child(
                group()
                    .child(heading("Download options"))
                    .child(self.speed.clone())
                    .child(components::field(
                        "Queue",
                        div().debug_selector(|| "add-queue".into()).child(
                            Select::new(&self.queue)
                                .id("add-queue")
                                .accessibility_label("Queue")
                                .w_full(),
                        ),
                        None,
                        cx,
                    )),
            )
            .child(
                group()
                    .border_t_1()
                    .border_color(cx.theme().border)
                    .pt(px(INSET))
                    .child(heading("Mirrors & verification"))
                    .child(field("Checksum", "add-sha256", &self.sha256))
                    .child(components::field(
                        "Mirror URLs (one per line, max 8)",
                        div().debug_selector(|| "add-mirror-urls".into()).child(
                            components::textarea(&self.mirrors)
                                .aria_label("Mirror URLs (one per line, max 8)"),
                        ),
                        mirror_error.map(DraftError::message),
                        cx,
                    ))
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(cx.theme().muted_foreground)
                            .child("Add a SHA-256 checksum to verify the file automatically. Only use mirrors you trust."),
                    ),
            )
            .child(
                group()
                    .border_t_1()
                    .border_color(cx.theme().border)
                    .pt(px(GAP))
                    .child(
                        components::disclosure(
                            "add-toggle-auth",
                            "Authentication & HTTP headers",
                            self.auth_expanded,
                        )
                        .on_click(cx.listener(|this, _, _, cx| {
                            this.auth_expanded = !this.auth_expanded;
                            cx.notify();
                        })),
                    )
                    .when(self.auth_expanded, |auth| {
                        auth.child(
                            h_flex()
                                .gap(px(GAP))
                                .child(field("Username", "add-username", &self.username).flex_1().min_w_0())
                                .child(field("Password", "add-password", &self.password).flex_1().min_w_0()),
                        )
                        .child(
                            div().self_start().debug_selector(|| "add-negotiated-auth".into()).child(
                                Checkbox::new("add-negotiated-auth")
                                    .label("Use Digest, NTLM, or Kerberos")
                                    .checked(draft.negotiated_auth)
                                    .on_change(cx.listener(|this, checked, _, cx| {
                                        let _ = this.root.update(cx, |root, cx| {
                                            root.model.downloads.dialogs.add.negotiated_auth = *checked;
                                            cx.notify();
                                        });
                                    })),
                            ),
                        )
                        .child(field("Cookie", "add-cookie", &self.cookie))
                        .child(field("Referrer", "add-referrer", &self.referrer))
                        .child(field("Extra headers", "add-headers", &self.headers))
                    }),
            )
    }
}

fn bind_input(
    cx: &mut Context<AddDownloadDialog>,
    window: &mut Window,
    input: &Entity<InputState>,
    field: AddField,
    subscriptions: &mut Vec<Subscription>,
) {
    subscriptions.push(cx.subscribe_in(
        input,
        window,
        move |this, input, event: &InputEvent, window, cx| match event {
            InputEvent::Change => this.changed(field, input, window, cx),
            InputEvent::Focus if field == AddField::Folder => {
                if let Some(root) = this.root.upgrade() {
                    root.update(cx, |root, cx| {
                        root.model.downloads.dialogs.add.folder_explicit = true;
                        cx.notify();
                    });
                }
            }
            InputEvent::PressEnter { .. } => this.submit_from_input(window, cx),
            _ => {}
        },
    ));
}

impl Render for AddDownloadDialog {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let (draft, error) = self
            .root
            .upgrade()
            .map(|root| {
                root.read_with(cx, |root, _| {
                    (
                        root.model.downloads.dialogs.add.clone(),
                        root.dialog_error.clone(),
                    )
                })
            })
            .unwrap_or_default();
        sync_input(&self.url, &draft.url, window, cx);
        sync_input(&self.folder, &draft.folder, window, cx);
        sync_input(&self.username, &draft.username, window, cx);
        sync_input(&self.password, &draft.password, window, cx);
        sync_input(&self.cookie, &draft.cookie, window, cx);
        sync_input(&self.referrer, &draft.referrer, window, cx);
        sync_input(&self.headers, &draft.headers, window, cx);
        sync_input(&self.sha256, &draft.sha256, window, cx);
        let advanced = draft.advanced;
        let advanced_opacity = components::motion_fraction(
            "manual-advanced",
            advanced,
            DISCLOSURE_DURATION,
            window,
            cx,
        );

        let validation = draft.validate().err();
        let url_error = error.as_deref().filter(|_| {
            matches!(
                validation,
                Some(DraftError::MissingUrl | DraftError::InvalidUrl)
            )
        });
        let folder_error = error.as_deref().filter(|_| {
            matches!(
                validation,
                Some(DraftError::MissingFolder | DraftError::InvalidFolder)
            )
        });
        let mirror_error = draft.mirror_urls().err();
        let global_error = error.clone().filter(|_| {
            url_error.is_none()
                && folder_error.is_none()
                && !matches!(
                    validation,
                    Some(DraftError::InvalidMirror | DraftError::TooManyMirrors)
                )
        });
        let width = px(FORM_WIDTH).min(window.viewport_size().width - px(SECTION));
        let destination = div()
            .id("add-folder-trigger")
            .on_mouse_down(
                gpui_kit::MouseButton::Left,
                cx.listener(|this, _, _, cx| {
                    if let Some(root) = this.root.upgrade() {
                        root.update(cx, |root, _| {
                            root.model.downloads.dialogs.add.folder_explicit = true
                        });
                    }
                }),
            )
            .child(input_widget("add-folder", &self.folder));
        let browse = div().debug_selector(|| "add-browse".into()).child(
            components::button("add-browse")
                .outline()
                .caption("Browse")
                .track_focus(&self.browse_focus)
                .on_click(cx.listener(|this, _, window, cx| this.pick_folder(window, cx))),
        );
        let url = div().debug_selector(|| "add-url".into()).child(
            components::input("add-url", &self.url)
                .aria_label("URL")
                .w_full()
                .suffix(
                    div().debug_selector(|| "add-paste-url".into()).child(
                        components::button("add-paste-url")
                            .ghost()
                            .caption("Paste")
                            .h(px(INLINE))
                            .px(px(GAP))
                            .on_click(
                                cx.listener(|this, _, window, cx| this.paste_url(window, cx)),
                            ),
                    ),
                ),
        );
        div()
            .id("add-fields")
            .flex()
            .flex_col()
            .gap(px(INSET))
            .child(forms::download_fields(
                url,
                forms::destination_controls(destination, browse, width < px(STACK_BROWSE_AT)),
                url_error,
                folder_error,
                cx,
            ))
            .when_some(draft.manifest_source(), |form, source| {
                form.child(self.manifest_fields(&source, cx))
            })
            .child(components::field(
                "Category",
                Select::new(&self.category)
                    .id("add-category")
                    .accessibility_label("Category")
                    .w_full(),
                None,
                cx,
            ))
            .child(
                components::disclosure("add-toggle-advanced", "Advanced", advanced).on_click(
                    cx.listener(|this, _, _, cx| {
                        if let Some(root) = this.root.upgrade() {
                            root.update(cx, |root, cx| {
                                let advanced = &mut root.model.downloads.dialogs.add.advanced;
                                *advanced = !*advanced;
                                cx.notify();
                            });
                        }
                    }),
                ),
            )
            .when(advanced, |form| {
                form.child(
                    self.advanced_options(&draft, mirror_error, cx)
                        .opacity(advanced_opacity),
                )
            })
            .when_some(global_error, |form, error| {
                form.child(
                    Text::Help
                        .style(div())
                        .text_color(cx.theme().danger)
                        .child(error),
                )
            })
    }
}

// ---------------------------------------------------------------------------
// Browser confirmation dialog
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum BrowserField {
    Filename,
    Folder,
}

struct BrowserConfirmDialog {
    root: WeakEntity<RootView>,
    filename: Entity<InputState>,
    folder: Entity<InputState>,
    _subscriptions: Vec<Subscription>,
    _root_subscription: Subscription,
}

impl BrowserConfirmDialog {
    fn new(
        root: Entity<RootView>,
        state: &BrowserConfirmState,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let filename = new_input(window, cx, &state.offer.filename, "file.zip");
        let folder = new_input(window, cx, &state.folder, "/home/user/Downloads");
        let mut subscriptions = Vec::new();
        subscriptions.push(cx.subscribe_in(
            &filename,
            window,
            |this, input, event: &InputEvent, window, cx| match event {
                InputEvent::Change => this.changed(BrowserField::Filename, input, window, cx),
                InputEvent::PressEnter { .. } => this.submit(window, cx),
                _ => {}
            },
        ));
        subscriptions.push(cx.subscribe_in(
            &folder,
            window,
            |this, input, event: &InputEvent, window, cx| match event {
                InputEvent::Change => this.changed(BrowserField::Folder, input, window, cx),
                InputEvent::PressEnter { .. } => this.submit(window, cx),
                _ => {}
            },
        ));
        let root_subscription = cx.observe(&root, |_, _, cx| cx.notify());
        Self {
            root: root.downgrade(),
            filename,
            folder,
            _subscriptions: subscriptions,
            _root_subscription: root_subscription,
        }
    }

    fn changed(
        &mut self,
        field: BrowserField,
        input: &Entity<InputState>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let value = input.read(cx).value().to_string();
        let capacity = match field {
            BrowserField::Filename => 2048,
            BrowserField::Folder => 1024,
        };
        let value = normalize(false, capacity, &value);
        if value != input.read(cx).value() {
            input.update(cx, |state, cx| state.set_value(value.clone(), window, cx));
        }
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                if let Some(state) = root.browser_confirm.as_mut() {
                    match field {
                        BrowserField::Filename => state.offer.filename = value,
                        BrowserField::Folder => state.folder = value,
                    }
                }
                cx.notify();
            });
        }
    }

    fn submit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| root.submit_browser_confirm(window, cx));
        }
    }
}

impl Render for BrowserConfirmDialog {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let Some(state) = self
            .root
            .upgrade()
            .and_then(|root| root.read_with(cx, |root, _| root.browser_confirm.clone()))
        else {
            return div().id("browser-fields").size_full();
        };
        sync_input(&self.filename, &state.offer.filename, window, cx);
        sync_input(&self.folder, &state.folder, window, cx);
        let muted = cx.theme().muted_foreground;

        let mut body = v_flex()
            .gap(px(INSET))
            .child(Text::Title.style(Label::new("Review download")));
        if let Some(media) = media_label(state.offer.media_kind) {
            body = body.child(Text::Help.style(Label::new(media)).text_color(muted));
        }
        body = body
            .child(
                Field::new().label("Download URL").child(
                    Text::Help
                        .style(Label::new(state.offer.url.clone()))
                        .text_color(muted),
                ),
            )
            .child(
                Field::new()
                    .label("Save as")
                    .child(input_widget("browser-filename", &self.filename)),
            )
            .child(
                Field::new().label("Destination folder").child(
                    h_flex()
                        .gap(px(GAP))
                        .w_full()
                        .child(
                            div()
                                .flex_1()
                                .min_w_0()
                                .child(input_widget("browser-folder", &self.folder)),
                        )
                        .child(
                            div().debug_selector(|| "browser-browse".to_string()).child(
                                components::button("browser-browse")
                                    .caption("Browse…")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        window.focus(&this.folder.read(cx).focus_handle(cx), cx);
                                    })),
                            ),
                        ),
                ),
            )
            .child(
                Text::Help
                    .style(Label::new(file_size_label(state.offer.total_bytes)))
                    .text_color(muted),
            );
        for line in context_lines(state.offer.context_flags) {
            body = body.child(Text::Help.style(Label::new(line)).text_color(muted));
        }
        let error = state.error.clone().or_else(|| {
            state
                .duplicate
                .then(|| "This URL is already in the queue.".to_string())
        });

        div().id("browser-fields").p(px(REGION)).child(
            v_flex()
                .gap(px(INSET))
                .child(body)
                .when_some(error, |this, error| {
                    this.child(
                        Text::Help
                            .style(Label::new(error))
                            .text_color(cx.theme().danger),
                    )
                }),
        )
    }
}

// ---------------------------------------------------------------------------
// Details and delete-file confirmation
// ---------------------------------------------------------------------------

struct DetailsMirrors {
    root: WeakEntity<RootView>,
    id: u32,
    rows: Option<Vec<crate::ipc::MirrorRecord>>,
    input: Entity<InputState>,
    error: Option<&'static str>,
}

impl DetailsMirrors {
    fn add(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let value = self.input.read(cx).value().to_string();
        let parsed = crate::model::parse_mirror_urls(&value, "");
        match parsed {
            Ok(urls) if urls.len() == 1 => self.change(&urls[0], true, window, cx),
            _ => {
                self.error = Some("Enter a valid HTTP(S) mirror URL.");
                cx.notify();
            }
        }
    }

    fn change(&mut self, url: &str, add: bool, window: &mut Window, cx: &mut Context<Self>) {
        let result = self.root.update(cx, |root, _| {
            let daemon = root
                .daemon
                .as_mut()
                .ok_or("Connect to the daemon to change mirrors.")?;
            let result = daemon
                .change_mirror(self.id, url, add)
                .map_err(|_| "Could not send the mirror change.")?;
            if !result.is_ok() {
                return Err("The daemon rejected the mirror change.");
            }
            Ok(daemon.list_mirrors(self.id))
        });
        self.error = match result {
            Ok(Ok(Ok(rows))) => {
                self.rows = Some(rows);
                if add {
                    self.input
                        .update(cx, |input, cx| input.set_value("", window, cx));
                }
                None
            }
            Ok(Ok(Err(_))) => Some("Mirror changed. Reopen details to reload the list."),
            Ok(Err(error)) => Some(error),
            Err(_) => Some("Download details closed."),
        };
        cx.notify();
    }
}

impl Render for DetailsMirrors {
    fn render(&mut self, _: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let muted = cx.theme().muted_foreground;
        let danger = cx.theme().danger;
        let Some(rows) = &self.rows else {
            return div().into_any_element();
        };
        div()
            .id("details-mirrors")
            .debug_selector(|| "details-mirrors".into())
            .px(px(REGION))
            .pb(px(REGION))
            .flex()
            .flex_col()
            .gap(px(INSET))
            .child(Text::Title.style(div()).child("Mirrors"))
            .when(rows.is_empty(), |section| {
                section.child(
                    Text::Help
                        .style(div())
                        .text_color(muted)
                        .child("No mirrors added."),
                )
            })
            .children(rows.clone().into_iter().map(|mirror| {
                let url = mirror.url.clone();
                h_flex()
                    .gap(px(INSET))
                    .items_start()
                    .child(
                        v_flex()
                            .min_w_0()
                            .flex_1()
                            .child(Text::Body.style(div()).child(mirror.url))
                            .child(
                                Text::Help
                                    .style(div())
                                    .text_color(muted)
                                    .child(mirror.status),
                            )
                            .when(!mirror.last_error.is_empty(), |row| {
                                row.child(
                                    Text::Help
                                        .style(div())
                                        .text_color(muted)
                                        .child(mirror.last_error),
                                )
                            }),
                    )
                    .child(
                        components::button(gpui_kit::SharedString::from(format!(
                            "remove-mirror-{url}"
                        )))
                        .ghost()
                        .caption("Remove")
                        .on_click(cx.listener(
                            move |this, _, window, cx| this.change(&url, false, window, cx),
                        )),
                    )
            }))
            .child(
                h_flex()
                    .gap(px(INSET))
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .child(input_widget("details-mirror-url", &self.input)),
                    )
                    .child(
                        components::button("details-add-mirror")
                            .outline()
                            .caption("Add mirror")
                            .on_click(cx.listener(|this, _, window, cx| this.add(window, cx))),
                    ),
            )
            .child(
                Text::Help
                    .style(div())
                    .text_color(muted)
                    .child("Changes to an active transfer apply on its next start or resume."),
            )
            .when_some(self.error, |section, error| {
                section.child(Text::Help.style(div()).text_color(danger).child(error))
            })
            .into_any_element()
    }
}

fn details_body(
    row: Option<&crate::model::DownloadRow>,
    details: Option<&DownloadDetails>,
    cx: &mut App,
) -> impl IntoElement {
    let muted = cx.theme().muted_foreground;
    let mut body = v_flex().gap(px(INSET)).w_full();
    match row {
        Some(row) => {
            use crate::model::Status;
            let unavailable = super::components::format::UNAVAILABLE;
            let eta = row
                .active_eta_seconds()
                .map_or_else(|| unavailable.to_owned(), format_eta);
            let size = if row.total_bytes > 0 {
                format_bytes(row.total_bytes)
            } else {
                unavailable.to_owned()
            };
            let speed = if row.status == Status::Active {
                super::components::format::rate(row.speed_bps)
            } else {
                unavailable.to_owned()
            };
            let progress = super::table::percentage(row)
                .map_or_else(|| unavailable.to_owned(), |value| format!("{value:.0}%"));
            for (label, value) in [
                ("Status", row.status.as_str().to_string()),
                ("URL", row.url.clone()),
                ("Destination", row.dest_path.clone()),
                ("Progress", progress),
                ("Received", format_bytes(row.bytes_received)),
                ("Size", size),
                ("Speed", speed),
                ("ETA", eta),
            ] {
                body = body.child(detail_line(label, &value, cx));
            }
            if !row.error.is_empty() {
                body = body.child(detail_line("Error", &row.error, cx));
            }
        }
        None => {
            body = body.child(
                Text::Help
                    .style(Label::new("This download is no longer in the list."))
                    .text_color(muted),
            );
        }
    }

    if let Some(details) = details {
        let mut options = vec![
            (
                "Speed limit",
                super::components::format::rate(details.speed_limit_bps),
            ),
            ("Cookie", details.cookie.clone()),
            ("Referrer", details.referrer.clone()),
            ("Extra headers", details.extra_headers.clone()),
            ("Expected checksum", details.expected_sha256.clone()),
            ("Auth user", details.auth_user.clone()),
        ];
        if !details.auth_user.is_empty() || details.has_password {
            options.push((
                "Password",
                if details.has_password {
                    "stored".to_string()
                } else {
                    "not set".to_string()
                },
            ));
        }
        for (label, value) in options {
            if value.is_empty() {
                continue;
            }
            body = body.child(detail_line(label, &value, cx));
        }
    } else if row.is_some() {
        body = body.child(
            Text::Help
                .style(Label::new("Request options are unavailable."))
                .text_color(muted),
        );
    }

    div().id("details-fields").p(px(REGION)).child(body)
}

fn detail_line(label: &'static str, value: &str, cx: &App) -> Div {
    let muted = cx.theme().muted_foreground;
    let foreground = cx.theme().foreground;
    v_flex()
        .gap(px(LABEL_GAP))
        .child(
            Text::Help
                .style(Label::new(label))
                .font_semibold()
                .text_color(muted),
        )
        .child(
            Text::Help
                .style(Label::new(value.to_string()))
                .text_color(foreground),
        )
}

// ---------------------------------------------------------------------------
// Shared widgets and pure helpers
// ---------------------------------------------------------------------------

/// `path_filename_from_url()`: the last URL path segment, percent-decoded,
/// with unsafe names replaced by a generic file name.
pub(crate) fn filename_from_url(url: &str) -> String {
    let trimmed = url.split(['?', '#']).next().unwrap_or("");
    let name = trimmed.rsplit(['/', '\\']).next().unwrap_or(trimmed);
    let name = if name.is_empty() {
        "download.bin"
    } else {
        name
    };
    let decoded = percent_decode_name(name);
    let chosen = if safe_disposition_name(&decoded) {
        decoded
    } else if safe_disposition_name(name) {
        name.to_string()
    } else {
        "download.bin".to_string()
    };
    truncate_utf8(chosen, 511)
}

fn percent_decode_name(name: &str) -> String {
    let bytes = name.as_bytes();
    let mut decoded = Vec::with_capacity(bytes.len());
    let mut index = 0;
    while index < bytes.len() {
        let byte = bytes[index];
        if byte == b'%'
            && index + 2 < bytes.len()
            && let (Some(high), Some(low)) =
                (hex_digit(bytes[index + 1]), hex_digit(bytes[index + 2]))
        {
            let escaped = high * 16 + low;
            if escaped >= 32 && escaped != 127 && escaped != b'/' && escaped != b'\\' {
                decoded.push(escaped);
                index += 3;
                continue;
            }
        }
        decoded.push(byte);
        index += 1;
    }
    String::from_utf8(decoded).unwrap_or_else(|_| name.to_string())
}

fn hex_digit(byte: u8) -> Option<u8> {
    match byte {
        b'0'..=b'9' => Some(byte - b'0'),
        b'a'..=b'f' => Some(byte - b'a' + 10),
        b'A'..=b'F' => Some(byte - b'A' + 10),
        _ => None,
    }
}

fn safe_disposition_name(name: &str) -> bool {
    !name.is_empty()
        && !name.contains("..")
        && !name
            .chars()
            .any(|character| character.is_control() || character == '/' || character == '\\')
}

/// Clamp to a byte budget without splitting a UTF-8 code point.
fn truncate_utf8(text: String, max_bytes: usize) -> String {
    if text.len() <= max_bytes {
        return text;
    }
    let mut end = max_bytes;
    while end > 0 && !text.is_char_boundary(end) {
        end -= 1;
    }
    text[..end].to_string()
}

pub(super) fn destination_path(folder: &str, url: &str) -> String {
    let filename = filename_from_url(url);
    // A Windows drive prefix in a URL-derived name must not replace the chosen folder.
    let filename = Path::new(&filename)
        .file_name()
        .unwrap_or("download.bin".as_ref());
    Path::new(folder)
        .join(filename)
        .to_string_lossy()
        .into_owned()
}

/// Normalize an optional request field: empty input becomes `None`.
pub(super) fn optional(value: &str) -> Option<String> {
    (!value.is_empty()).then(|| value.to_string())
}

fn media_label(media_kind: u32) -> Option<&'static str> {
    match media_kind {
        BROWSER_MEDIA_HLS => Some("HLS stream"),
        BROWSER_MEDIA_DASH => Some("DASH stream"),
        BROWSER_MEDIA_VIDEO => Some("Direct video"),
        _ => None,
    }
}

fn context_lines(flags: u32) -> Vec<&'static str> {
    let mut lines = Vec::new();
    if flags != 0 {
        lines.push(if flags & BROWSER_HAS_COOKIE != 0 {
            "Includes browser cookies"
        } else {
            "Includes browser request headers"
        });
        lines.push(
            if flags & (BROWSER_HAS_USER_AGENT | BROWSER_HAS_REFERER)
                == (BROWSER_HAS_USER_AGENT | BROWSER_HAS_REFERER)
            {
                "User agent and referer available"
            } else if flags & BROWSER_HAS_USER_AGENT != 0 {
                "User agent available"
            } else if flags & BROWSER_HAS_REFERER != 0 {
                "Referer available"
            } else {
                "Confirm to use this browser session"
            },
        );
    }
    lines
}

fn file_size_label(total_bytes: u64) -> String {
    if total_bytes == 0 {
        "File size · unknown".to_string()
    } else {
        format!("File size · {}", format_bytes(total_bytes))
    }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::DraftError;
    use crate::offer::filename_valid;
    use gpui_kit::test::TestWindowExt as _;
    use gpui_kit::{Modifiers, TestAppContext, px};

    fn draw(cx: &mut gpui_kit::VisualTestContext) {
        cx.update(|window, cx| window.render_frame(cx));
    }

    fn click(cx: &mut gpui_kit::VisualTestContext, selector: &'static str) {
        let bounds = cx
            .debug_bounds(selector)
            .unwrap_or_else(|| panic!("{selector} is not rendered"));
        cx.simulate_click(bounds.center(), Modifiers::none());
    }

    fn scroll_add_form_to_bottom(cx: &mut gpui_kit::VisualTestContext) {
        let x = cx.debug_bounds("add-folder").unwrap().left() - px(LABEL_GAP);
        let y = cx.debug_bounds("add-download-submit").unwrap().top() - px(CONTROL);
        cx.simulate_event(gpui_kit::ScrollEvent {
            position: gpui_kit::point(x, y),
            delta: gpui_kit::ScrollDelta::Pixels(gpui_kit::point(px(0.), -px(ADD_BODY_MAX_HEIGHT))),
            ..Default::default()
        });
        draw(cx);
    }

    #[gpui_kit::test]
    fn escape_dismisses_speed_limit_editor(cx: &mut TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        root.update_in(cx, |view, window, cx| {
            view.show_speed_limit(2, 4096, window, cx)
        });
        draw(cx);
        assert!(cx.debug_bounds("bandwidth-amount").is_some());
        assert!(cx.debug_bounds("bandwidth-toggle").is_none());
        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(cx.debug_bounds("bandwidth-amount").is_none());
    }

    #[gpui_kit::test]
    fn open_add_form_refreshes_and_assigns_a_named_queue(cx: &mut TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        let dialog = cx.update(|window, cx| {
            cx.new(|cx| {
                AddDownloadDialog::new(
                    root.clone(),
                    &AddDownloadDraft::default(),
                    vec![],
                    vec![],
                    window,
                    cx,
                )
            })
        });
        root.update_in(cx, |root, _, cx| {
            root.model.downloads.apply_queues(vec![crate::model::Queue {
                id: 8,
                name: "Night".into(),
                ..Default::default()
            }]);
            cx.notify();
        });
        cx.run_until_parked();
        dialog.update_in(cx, |view, _, cx| {
            assert_eq!(view.queue_rows[0].name, "Night");
            view.set_queue("Night".into(), cx);
        });
        assert_eq!(
            root.read_with(cx, |view, _| view.model.downloads.dialogs.add.queue_id),
            8
        );
    }

    #[gpui_kit::test]
    fn add_dialog_types_after_clicking_the_toolbar_button(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        click(cx, "action-add");
        draw(cx);

        cx.simulate_input("https://example.com/a.zip");

        view.read_with(cx, |view, _| {
            assert!(view.model.downloads.dialogs.is_open(Dialog::AddDownload));
            assert_eq!(
                view.model.downloads.dialogs.add.url,
                "https://example.com/a.zip"
            );
        });
    }

    #[gpui_kit::test]
    fn new_download_offers_manifest_probe_for_pasted_manifest_urls(cx: &mut TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        root.update_in(cx, |root, window, cx| root.open_add_download(window, cx));
        draw(cx);
        assert!(cx.debug_bounds("add-probe-manifest").is_none());
        cx.simulate_input("https://example.com/movie.M3U8?token=query#player");
        draw(cx);
        assert!(cx.debug_bounds("add-probe-manifest").is_some());
        cx.simulate_keystrokes("secondary-a");
        cx.simulate_input("https://example.com/file.zip?name=movie.mpd");
        draw(cx);
        assert!(cx.debug_bounds("add-probe-manifest").is_none());
    }

    #[gpui_kit::test]
    fn new_download_keeps_track_ids_bound_to_the_probed_request(cx: &mut TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        let (form, source) = root.update_in(cx, |root_view, window, cx| {
            let dialogs = &mut root_view.model.downloads.dialogs;
            dialogs.open(Dialog::AddDownload);
            dialogs.add.url = "https://example.com/episode.mpd?token=1".into();
            let draft = dialogs.add.clone();
            let source = draft.manifest_source().unwrap();
            let root = cx.entity();
            let form =
                cx.new(|cx| AddDownloadDialog::new(root, &draft, vec![], vec![], window, cx));
            let body = form.clone();
            window.open_dialog(cx, move |dialog, _, _| dialog.child(body.clone()));
            (form, source)
        });
        form.update_in(cx, |form, window, cx| {
            form.manifest_probe = Some((source.clone(), ManifestProbe::Loading));
            form.apply_manifest_probe(
                source,
                Ok(BrowserMediaInfo {
                    status: "ready".into(),
                    variants: vec![OfferTrack {
                        id: "v2.1500000".into(),
                        height: 720,
                        bandwidth: 1_500_000,
                        supported: true,
                        ..OfferTrack::default()
                    }],
                    ..BrowserMediaInfo::default()
                }),
                window,
                cx,
            );
        });
        draw(cx);
        assert!(cx.debug_bounds("add-probe-manifest").is_some());
        form.update_in(cx, |form, window, cx| {
            let Some((_, ManifestProbe::Ready(fields))) = &form.manifest_probe else {
                panic!("Expected a video picker");
            };
            assert_eq!(fields[0].id, "add-video-track");
            fields[0].select.update(cx, |state, cx| {
                state.set_selected_index(Some(IndexPath::new(1)), window, cx);
                cx.emit(SelectEvent::Confirm(Some("720p · 1.5 Mbps".into())));
            });
        });
        root.update_in(cx, |root, _, cx| {
            let draft = &mut root.model.downloads.dialogs.add;
            let Some(ManifestChoice::Selected(selection)) = draft.current_manifest_choice() else {
                panic!("Expected a selected video track");
            };
            assert_eq!(selection.video, "v2.1500000");
            draft.headers = "X-Token: changed".into();
            assert!(draft.current_manifest_choice().is_none());
            cx.notify();
        });
    }

    #[gpui_kit::test]
    fn clicking_the_folder_field_marks_it_explicit(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        assert!(!view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.add.folder_explicit
        }));
        click(cx, "add-folder");
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.add.folder_explicit
        }));
    }

    #[gpui_kit::test]
    fn close_button_dismisses_the_add_dialog(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.simulate_window_decorations_change(
            cx.windows()[0],
            gpui_kit::Decorations::Client {
                tiling: gpui_kit::Tiling::default(),
            },
        );
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.update(|window, cx| window.within("dialog-close").click("close", cx));
        draw(cx);
        assert!(!view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::AddDownload)
        }));
    }

    #[gpui_kit::test]
    fn escape_and_backdrop_close_the_add_dialog(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::AddDownload)
        }));

        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(
            !view.read_with(cx, |view, _| {
                view.model.downloads.dialogs.is_open(Dialog::AddDownload)
            }),
            "escape should close the modal"
        );

        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.simulate_click(gpui_kit::point(px(20.), px(300.)), Modifiers::none());
        draw(cx);
        assert!(
            !view.read_with(cx, |view, _| {
                view.model.downloads.dialogs.is_open(Dialog::AddDownload)
            }),
            "a backdrop click should close the modal"
        );
    }

    #[gpui_kit::test]
    fn url_field_accepts_clipboard_paste(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| {
            view.open_add_download(window, cx);
        });
        draw(cx);
        cx.write_to_clipboard(gpui_kit::ClipboardItem::new_string(
            "https://example.com/pasted.zip\n".to_string(),
        ));

        cx.simulate_keystrokes("ctrl-v");

        view.read_with(cx, |view, _| {
            assert_eq!(
                view.model.downloads.dialogs.add.url,
                "https://example.com/pasted.zip"
            );
        });
    }

    #[gpui_kit::test]
    fn paste_button_enables_download_and_returns_focus_to_url(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.update(|window, _| assert_eq!(window.find("add-submit").disabled(), Some(true)));
        cx.simulate_input("  ");
        draw(cx);
        cx.update(|window, _| assert_eq!(window.find("add-submit").disabled(), Some(true)));

        cx.write_to_clipboard(gpui_kit::ClipboardItem::new_string(
            "  https://example.com/pasted.zip\n".to_owned(),
        ));
        click(cx, "add-paste-url");
        draw(cx);
        cx.update(|window, _| assert_ne!(window.find("add-submit").disabled(), Some(true)));
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.url.clone()),
            "https://example.com/pasted.zip"
        );

        cx.simulate_keystrokes("enter");
        draw(cx);
        assert!(!view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::AddDownload)
        }));
    }

    #[gpui_kit::test]
    fn expanded_add_dialog_scrolls_between_pinned_header_and_footer(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.simulate_resize(gpui_kit::size(px(1000.), px(720.)));
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.update(|window, cx| window.click("add-toggle-advanced", cx));
        draw(cx);
        let close = cx.update(|window, _| window.find("close").bounds());
        let footer = cx.debug_bounds("add-download-submit").unwrap();
        let queue = cx.debug_bounds("add-queue").unwrap();
        assert!(queue.bottom() < footer.top());
        assert_eq!(
            footer.center().y,
            cx.debug_bounds("open-batch-add").unwrap().center().y,
        );
        assert!(cx.debug_bounds("add-username").is_none());

        scroll_add_form_to_bottom(cx);
        cx.update(|window, cx| window.click("add-toggle-auth", cx));
        draw(cx);
        let username = cx.debug_bounds("add-username").unwrap();
        let password = cx.debug_bounds("add-password").unwrap();
        assert_eq!(username.top(), password.top());
        assert!(username.right() < password.left());

        scroll_add_form_to_bottom(cx);
        let headers = cx.debug_bounds("add-headers").unwrap();
        assert!(headers.top() > close.bottom());
        assert!(headers.bottom() < footer.top());
        assert_eq!(close, cx.update(|window, _| window.find("close").bounds()));
        assert_eq!(footer, cx.debug_bounds("add-download-submit").unwrap());
    }

    #[gpui_kit::test]
    fn add_dialog_rejects_non_http_url(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| {
            view.open_add_download(window, cx);
        });
        draw(cx);

        cx.simulate_input("ftp://example.com/file.zip");
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.url.clone()),
            "ftp://example.com/file.zip"
        );

        draw(cx);
        click(cx, "add-download-submit");

        view.read_with(cx, |view, _| {
            assert!(view.model.downloads.dialogs.is_open(Dialog::AddDownload));
            assert_eq!(
                view.dialog_error.as_deref(),
                Some(DraftError::InvalidUrl.message())
            );
            assert_eq!(view.model.total_count(), 10);
            assert_eq!(
                view.model.downloads.dialogs.add.url,
                "ftp://example.com/file.zip"
            );
        });
    }

    #[gpui_kit::test]
    fn add_dialog_validates_mirror_field(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.simulate_input("https://primary.test/file");
        cx.simulate_resize(gpui_kit::size(px(1000.), px(1100.)));
        draw(cx);
        cx.update(|window, cx| window.click("add-toggle-advanced", cx));
        draw(cx);
        assert!(cx.debug_bounds("add-mirror-urls").is_some());
        click(cx, "add-mirror-urls");
        cx.simulate_input("ftp://mirror.test/file");
        draw(cx);
        view.read_with(cx, |view, _| {
            assert_eq!(
                view.model.downloads.dialogs.add.mirror_urls(),
                Err(DraftError::InvalidMirror)
            );
        });
    }

    #[gpui_kit::test]
    fn details_renders_mirrors(cx: &mut TestAppContext) {
        let (root, cx) = crate::ui::add_root_window(cx);
        root.update_in(cx, |_, window, cx| {
            let weak = cx.entity().downgrade();
            let section = cx.new(|cx| DetailsMirrors {
                root: weak,
                id: 1,
                rows: Some(vec![crate::ipc::MirrorRecord {
                    url: "https://mirror.test/file".into(),
                    status: "rejected".into(),
                    last_error: "Length mismatch".into(),
                }]),
                input: new_input(window, cx, "", ""),
                error: None,
            });
            window.open_dialog(cx, move |dialog, _, _| dialog.child(section.clone()));
        });
        draw(cx);
        assert!(cx.debug_bounds("details-mirrors").is_some());
        assert!(cx.debug_bounds("details-mirror-url").is_some());
    }

    #[gpui_kit::test]
    fn add_bandwidth_control_validates_decimal_input(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.simulate_input("https://example.com/file.zip");
        let folder = cx.debug_bounds("add-folder").unwrap();
        cx.update(|window, cx| {
            let advanced = window.find("add-toggle-advanced").bounds();
            assert_eq!(advanced.left(), folder.left());
            assert!(advanced.right() < folder.right());
            window.click("add-toggle-advanced", cx);
        });
        draw(cx);
        assert!(cx.debug_bounds("bandwidth-amount").is_none());

        click(cx, "bandwidth-toggle");
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.validate()),
            Ok(5 * 1024 * 1024)
        );

        click(cx, "bandwidth-amount");
        cx.simulate_keystrokes("ctrl-a");
        cx.simulate_input("1.5");
        draw(cx);
        assert!(cx.debug_bounds("bandwidth-error").is_none());
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.validate()),
            Ok(1536 * 1024)
        );

        cx.simulate_keystrokes("ctrl-a");
        cx.simulate_input("-1");
        draw(cx);
        assert!(cx.debug_bounds("bandwidth-error").is_some());
        click(cx, "add-download-submit");
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::AddDownload)
        }));

        draw(cx);
        click(cx, "bandwidth-toggle");
        draw(cx);
        assert!(cx.debug_bounds("bandwidth-amount").is_none());
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.validate()),
            Ok(0)
        );
    }

    #[gpui_kit::test]
    fn add_dialog_resets_after_successful_submit(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        let default_folder = view.read_with(cx, |view, _| view.model.default_folder.clone());

        view.update_in(cx, |view, window, cx| {
            view.open_add_download(window, cx);
            view.model.downloads.dialogs.add.advanced = true;
            view.model.downloads.dialogs.add.cookie = "session=1".to_string();
            view.model.downloads.dialogs.add.sha256 = "ab".repeat(64);
            view.model.downloads.dialogs.add.speed_limit =
                crate::model::bandwidth::BandwidthLimit::from_bytes(1024);
            cx.notify();
        });
        draw(cx);

        cx.simulate_input("https://example.com/files/report.pdf");
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.url.clone()),
            "https://example.com/files/report.pdf"
        );

        draw(cx);
        scroll_add_form_to_bottom(cx);
        cx.update(|window, cx| window.click("add-toggle-auth", cx));
        draw(cx);
        scroll_add_form_to_bottom(cx);
        click(cx, "add-username");
        cx.simulate_input("campus-user");
        click(cx, "add-password");
        cx.simulate_input("test-password");
        click(cx, "add-negotiated-auth");
        view.read_with(cx, |view, _| {
            let add = &view.model.downloads.dialogs.add;
            assert_eq!(add.username, "campus-user");
            assert!(add.password == "test-password");
            assert!(add.negotiated_auth);
        });
        click(cx, "add-download-submit");

        view.read_with(cx, |view, _| {
            assert!(!view.model.downloads.dialogs.is_open(Dialog::AddDownload));
            assert!(view.dialog_error.is_none());

            let add = &view.model.downloads.dialogs.add;
            assert!(add.url.is_empty());
            assert!(add.username.is_empty() && add.password.is_empty());
            assert!(!add.negotiated_auth);
            assert!(add.cookie.is_empty());
            assert!(add.sha256.is_empty());
            assert!(!add.advanced);
            assert_eq!(add.speed_limit.bytes_per_sec(), Ok(0));
            assert_eq!(add.folder, default_folder);

            assert_eq!(view.model.total_count(), 11);
            let row = &view.model.downloads.rows()[0];
            assert_eq!(row.url, "https://example.com/files/report.pdf");
            assert_eq!(
                Path::new(&row.dest_path),
                Path::new(&default_folder).join("report.pdf")
            );
        });
    }

    #[gpui_kit::test]
    fn add_download_is_visible_before_completion_from_completed_view(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        let completed =
            cx.update(|window, _| window.within("sidebar").find_by_label("Completed").bounds());
        cx.simulate_click(completed.center(), Modifiers::none());
        draw(cx);
        click(cx, "action-add");
        cx.simulate_input("https://example.com/new-download.zip");
        draw(cx);
        click(cx, "add-download-submit");

        view.read_with(cx, |view, _| {
            let row = &view.model.downloads.rows()[0];
            assert_eq!(row.id, 11);
            assert_eq!(row.filename(), "new-download.zip");
            assert_eq!(row.status, crate::model::Status::Queued);
        });
        assert!(cx.debug_bounds("download-11").is_some());
    }

    #[gpui_kit::test]
    fn add_dialog_accepts_clipboard_paste(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| {
            view.open_add_download(window, cx);
        });
        draw(cx);
        cx.write_to_clipboard(gpui_kit::ClipboardItem::new_string(
            "https://paste.example/file.zip\n".to_string(),
        ));
        cx.simulate_keystrokes("ctrl-v");

        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.url.clone()),
            "https://paste.example/file.zip"
        );
    }

    #[test]
    fn filename_and_url_helpers_match_the_c_rules() {
        assert!(filename_valid("report.pdf"));
        assert!(filename_valid("archive.tar.zst"));
        assert!(!filename_valid(""));
        assert!(!filename_valid("."));
        assert!(!filename_valid(".."));
        assert!(!filename_valid("a/b"));
        assert!(!filename_valid("a\\b"));

        assert_eq!(
            filename_from_url("https://example.com/a/b/file.zip?token=1#top"),
            "file.zip"
        );
        assert_eq!(filename_from_url("https://example.com/"), "download.bin");
        assert_eq!(filename_from_url("https://example.com"), "example.com");
        assert_eq!(
            filename_from_url("https://example.com/report%20final.pdf"),
            "report final.pdf"
        );
        assert_eq!(
            filename_from_url("https://example.com/a%2Fb.bin"),
            "a%2Fb.bin"
        );
        assert_eq!(filename_from_url("https://example.com/.."), "download.bin");
    }

    #[test]
    fn browser_confirm_validates_url_filename_and_folder() {
        let offer = BrowserOffer {
            offer_id: 7,
            url: "https://example.com/core-tool.tar.zst".to_string(),
            filename: "core-tool.tar.zst".to_string(),
            total_bytes: 84_600_000,
            context_flags: BROWSER_HAS_COOKIE | BROWSER_HAS_USER_AGENT,
            media_kind: 0,
        };
        let folder = crate::platform::test_download_directory();
        let mut state = BrowserConfirmState::new(offer, folder);
        assert_eq!(
            Path::new(&state.validate().unwrap()),
            Path::new(folder).join("core-tool.tar.zst")
        );

        state.offer.url = "ftp://example.com/file".to_string();
        assert!(state.validate().is_err());

        state.offer.url = "https://example.com/file".to_string();
        state.offer.filename = "nested/file.zip".to_string();
        assert!(state.validate().is_err());

        state.offer.filename = "file.zip".to_string();
        state.folder.clear();
        assert!(state.validate().is_err());
    }
}
