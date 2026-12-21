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

use std::path::Path;

use crate::ipc::{AddOptions, DownloadDetails};
use crate::model::{AddDownloadDraft, Dialog, DraftError, format_bytes, is_http_url};
use gpui_kit::component::{
    ActiveTheme as _, IconName, IndexPath, StyledExt as _, WindowExt as _,
    button::{Button, ButtonVariants as _},
    checkbox::Checkbox,
    dialog::DialogFooter,
    form::{Field, Form},
    group_box::{GroupBox, GroupBoxVariants as _},
    h_flex,
    input::{InputEvent, InputState},
    label::Label,
    notification::Notification,
    select::{SearchableVec, Select, SelectEvent, SelectState},
    v_flex,
};
use gpui_kit::{
    App, Context, Div, Entity, Focusable as _, Render, Subscription, WeakEntity, Window, div,
    prelude::*, rems,
};

use super::RootView;
use super::bandwidth::{BandwidthControl, Scope};
use super::forms::{input_widget, new_input, normalize, sync_input};

/// `IPC_BROWSER_HAS_COOKIE` / `HAS_USER_AGENT` / `HAS_REFERER`.
pub(crate) const BROWSER_HAS_COOKIE: u32 = 1;
pub(crate) const BROWSER_HAS_USER_AGENT: u32 = 2;
pub(crate) const BROWSER_HAS_REFERER: u32 = 4;

/// `IPC_BROWSER_MEDIA_*` values.
pub(crate) const BROWSER_MEDIA_HLS: u32 = 1;
pub(crate) const BROWSER_MEDIA_DASH: u32 = 2;
pub(crate) const BROWSER_MEDIA_VIDEO: u32 = 3;

/// Dialog widths in rem so the forms scale with the theme base font. The
/// values are the narrowest widths that keep field labels and footer actions
/// on one line at the default product base font.
const ADD_DIALOG_WIDTH_REMS: f32 = 44.5;
const BROWSER_DIALOG_WIDTH_REMS: f32 = 41.5;
const DETAILS_DIALOG_WIDTH_REMS: f32 = 47.7;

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
        let width = rems(ADD_DIALOG_WIDTH_REMS).to_pixels(window.rem_size());
        let root = cx.entity();
        let weak = root.downgrade();
        let view = cx.new(|cx| AddDownloadDialog::new(root, &draft, queues, window, cx));
        window.open_dialog(cx, move |dialog, _, _| {
            let weak = weak.clone();
            let weak_submit = weak.clone();
            dialog
                .title("New download")
                .w(width)
                .child(view.clone())
                .footer(
                    DialogFooter::new()
                        .child(div().debug_selector(|| "add-cancel".to_string()).child(
                            Button::new("add-cancel").label("Cancel").on_click({
                                let weak = weak.clone();
                                move |_, window, cx| {
                                    if let Some(root) = weak.upgrade() {
                                        root.update(cx, |root, cx| root.close_add_download(cx));
                                    }
                                    window.close_dialog(cx);
                                }
                            }),
                        ))
                        .child(
                            div()
                                .debug_selector(|| "add-download-submit".to_string())
                                .child(
                                    Button::new("add-submit")
                                        .label("Download")
                                        .primary()
                                        .on_click(move |_, window, cx| {
                                            if let Some(root) = weak_submit.upgrade() {
                                                root.update(cx, |root, cx| {
                                                    root.submit_add_download(window, cx)
                                                });
                                            }
                                        }),
                                ),
                        ),
                )
                .on_close(move |_, _, cx| {
                    if let Some(root) = weak.upgrade() {
                        root.update(cx, |root, cx| root.close_add_download(cx));
                    }
                })
        });
        cx.notify();
    }

    pub(crate) fn close_add_download(&mut self, cx: &mut Context<Self>) {
        self.model.downloads.dialogs.close();
        self.dialog_error = None;
        cx.notify();
    }

    /// Validates the draft, enqueues it through the daemon, then resets the
    /// form. In preview mode (no daemon) it falls back to a local row.
    pub(crate) fn submit_add_download(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        match self.model.downloads.dialogs.add.validate() {
            Ok(speed_limit) => {
                let add = &self.model.downloads.dialogs.add;
                let url = add.url.clone();
                let dest_path = destination_path(&add.folder, &url);
                let auto = !add.folder_explicit;
                let options = AddOptions {
                    cookie: optional(&add.cookie),
                    referrer: optional(&add.referrer),
                    extra_headers: optional(&add.headers),
                    expected_sha256: optional(&add.sha256),
                    speed_limit_bps: speed_limit,
                    queue_id: add.queue_id,
                    auto_directory: auto,
                    ..Default::default()
                };

                let outcome = self
                    .daemon
                    .as_mut()
                    .map(|daemon| daemon.add_download(&url, &dest_path, &options, true));
                match outcome {
                    Some(Ok(outcome)) if outcome.is_duplicate() => {
                        self.dialog_error =
                            Some("This URL is already in the download queue.".to_string());
                    }
                    Some(Ok(outcome)) if outcome.result.is_ok() => {
                        if outcome.id != 0 {
                            self.show_new_download(outcome.id, url, dest_path, window, cx);
                        }
                        self.finish_add_success();
                        window.close_dialog(cx);
                    }
                    Some(Ok(_)) => {
                        self.dialog_error = Some("The daemon rejected the download.".to_string());
                    }
                    Some(Err(_)) => {
                        self.model.connected = false;
                        self.dialog_error = Some("Could not reach the daemon.".to_string());
                    }
                    None if self.live => {
                        self.dialog_error = Some("Could not reach the daemon.".to_string());
                    }
                    None => {
                        let id = self.next_local_id();
                        self.show_new_download(id, url, dest_path, window, cx);
                        self.finish_add_success();
                        window.close_dialog(cx);
                    }
                }
            }
            Err(DraftError::InvalidSpeedLimit(_)) => {
                self.model.downloads.dialogs.add.advanced = true;
                self.dialog_error = None;
            }
            Err(error) => {
                self.dialog_error = Some(error.message().to_string());
            }
        }
        cx.notify();
    }

    fn finish_add_success(&mut self) {
        let default_folder = self.model.default_folder.clone();
        self.model.downloads.dialogs.add.reset(default_folder);
        self.model.downloads.dialogs.close();
        self.dialog_error = None;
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
        let width = rems(BROWSER_DIALOG_WIDTH_REMS).to_pixels(window.rem_size());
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
                        .child(div().debug_selector(|| "browser-cancel".to_string()).child(
                            Button::new("browser-cancel").label("Cancel").on_click({
                                let weak = weak.clone();
                                move |_, window, cx| {
                                    if let Some(root) = weak.upgrade() {
                                        root.update(cx, |root, cx| root.close_browser_confirm(cx));
                                    }
                                    window.close_dialog(cx);
                                }
                            }),
                        ))
                        .child(
                            div()
                                .debug_selector(|| "browser-confirm-submit".to_string())
                                .child(
                                    Button::new("browser-submit")
                                        .label("Download")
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
            .rsplit('/')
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
                    "This removes the download from the list and permanently deletes the file if it’s still on disk.",
                )
                .ok_text("Delete file")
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
        let width = rems(DETAILS_DIALOG_WIDTH_REMS).to_pixels(window.rem_size());
        let weak = cx.entity().downgrade();
        let weak_close = weak.clone();
        window.open_dialog(cx, move |dialog, _, cx| {
            let weak_close = weak_close.clone();
            let weak_button = weak.clone();
            dialog
                .title("Download details")
                .w(width)
                .child(details_body(row.as_ref(), details.as_ref(), cx))
                .footer(
                    DialogFooter::new().child(
                        Button::new("details-close").label("Close").on_click(
                            move |_, window, cx| {
                                if let Some(root) = weak_button.upgrade() {
                                    root.update(cx, |root, cx| root.close_details(cx));
                                }
                                window.close_dialog(cx);
                            },
                        ),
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
            let removed = match self.daemon.as_mut() {
                Some(daemon) => daemon.remove(id, true).is_ok_and(|result| result.is_ok()),
                None => !self.live,
            };
            if removed {
                self.model.downloads.remove_row(id);
                self.model.downloads.sync_selection();
            } else {
                window.push_notification(
                    Notification::error("Could not delete the downloaded file."),
                    cx,
                );
            }
        }
        cx.notify();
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
            Self::Headers => 4096,
            Self::Sha256 => 65,
        }
    }

    fn value_mut(self, draft: &mut AddDownloadDraft) -> &mut String {
        match self {
            Self::Url => &mut draft.url,
            Self::Folder => &mut draft.folder,
            Self::Cookie => &mut draft.cookie,
            Self::Referrer => &mut draft.referrer,
            Self::Headers => &mut draft.headers,
            Self::Sha256 => &mut draft.sha256,
        }
    }
}

struct AddDownloadDialog {
    root: WeakEntity<RootView>,
    url: Entity<InputState>,
    folder: Entity<InputState>,
    cookie: Entity<InputState>,
    referrer: Entity<InputState>,
    headers: Entity<InputState>,
    sha256: Entity<InputState>,
    speed: Entity<BandwidthControl>,
    queue: Entity<SelectState<SearchableVec<String>>>,
    _subscriptions: Vec<Subscription>,
    _root_subscription: Subscription,
}

impl AddDownloadDialog {
    fn new(
        root: Entity<RootView>,
        draft: &AddDownloadDraft,
        queues: Vec<crate::model::Queue>,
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
            .position(|queue| queue.id == draft.queue_id)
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
        let root_subscription = cx.observe(&root, |_, _, cx| cx.notify());

        let mut subscriptions = Vec::new();
        let url = new_input(window, cx, &draft.url, "https://example.com/file.zip");
        let folder = new_input(window, cx, &draft.folder, "/home/user/Downloads");
        let cookie = new_input(window, cx, &draft.cookie, "session=…");
        let referrer = new_input(window, cx, &draft.referrer, "https://example.com/page");
        let headers = new_input(window, cx, &draft.headers, "Authorization: Bearer …");
        let sha256 = new_input(window, cx, &draft.sha256, "Optional checksum");
        let speed = cx.new(|cx| {
            BandwidthControl::new(&root, Scope::Download, &draft.speed_limit, window, cx)
        });

        bind_input(cx, window, &url, AddField::Url, &mut subscriptions);
        bind_input(cx, window, &folder, AddField::Folder, &mut subscriptions);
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

        Self {
            root: root.downgrade(),
            url,
            folder,
            cookie,
            referrer,
            headers,
            sha256,
            speed,
            queue,
            _subscriptions: subscriptions,
            _root_subscription: root_subscription,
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
                let queue_id = if name == "Default queue" {
                    0
                } else {
                    root.model
                        .downloads
                        .queues()
                        .iter()
                        .find(|queue| queue.name == name)
                        .map(|queue| queue.id)
                        .unwrap_or(0)
                };
                root.model.downloads.dialogs.add.queue_id = queue_id;
                cx.notify();
            });
        }
    }

    fn pick_folder(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(root) = self.root.upgrade() else {
            return;
        };
        root.update(cx, |root, cx| root.pick_add_folder(window, cx));
    }

    fn submit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| root.submit_add_download(window, cx));
        }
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
            InputEvent::PressEnter { .. } => this.submit(window, cx),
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
        sync_input(&self.cookie, &draft.cookie, window, cx);
        sync_input(&self.referrer, &draft.referrer, window, cx);
        sync_input(&self.headers, &draft.headers, window, cx);
        sync_input(&self.sha256, &draft.sha256, window, cx);
        let advanced = draft.advanced;

        let mut form = Form::vertical()
            .child(
                Field::new()
                    .label("URL")
                    .child(input_widget("add-url", &self.url)),
            )
            .child(
                Field::new().label("Save to").child(
                    h_flex()
                        .gap_2()
                        .w_full()
                        .child(
                            div()
                                .flex_1()
                                .min_w_0()
                                .on_mouse_down(
                                    gpui_kit::MouseButton::Left,
                                    cx.listener(|this, _, _, cx| {
                                        if let Some(root) = this.root.upgrade() {
                                            root.update(cx, |root, cx| {
                                                root.model.downloads.dialogs.add.folder_explicit =
                                                    true;
                                                cx.notify();
                                            });
                                        }
                                    }),
                                )
                                .child(input_widget("add-folder", &self.folder)),
                        )
                        .child(
                            div().debug_selector(|| "add-browse".to_string()).child(
                                Button::new("add-browse").label("Choose folder").on_click(
                                    cx.listener(|this, _, window, cx| {
                                        this.pick_folder(window, cx);
                                    }),
                                ),
                            ),
                        ),
                ),
            )
            .child(
                Field::new().label_indent(false).child(
                    div()
                        .debug_selector(|| "add-toggle-advanced".to_string())
                        .child(
                            Checkbox::new("add-toggle-advanced")
                                .checked(advanced)
                                .label("Show advanced options")
                                .on_click(cx.listener(|this, checked, _, cx| {
                                    if let Some(root) = this.root.upgrade() {
                                        root.update(cx, |root, cx| {
                                            root.model.downloads.dialogs.add.advanced = *checked;
                                            cx.notify();
                                        });
                                    }
                                    cx.notify();
                                })),
                        ),
                ),
            );

        if advanced {
            form = form.child(
                Field::new().label_indent(false).child(
                    GroupBox::new()
                        .id("add-advanced-options")
                        .title("Advanced options")
                        .outline()
                        .child(
                            Form::vertical()
                                .child(
                                    Field::new()
                                        .label("Cookie")
                                        .child(input_widget("add-cookie", &self.cookie)),
                                )
                                .child(
                                    Field::new()
                                        .label("Referrer")
                                        .child(input_widget("add-referrer", &self.referrer)),
                                )
                                .child(
                                    Field::new()
                                        .label("Extra headers")
                                        .child(input_widget("add-headers", &self.headers)),
                                )
                                .child(
                                    Field::new()
                                        .label("SHA-256")
                                        .child(input_widget("add-sha256", &self.sha256)),
                                )
                                .child(
                                    Field::new().label("Queue").child(
                                        div()
                                            .debug_selector(|| "add-queue".to_string())
                                            .w_full()
                                            .child(
                                                Select::new(&self.queue)
                                                    .id("add-queue")
                                                    .accessibility_label("Queue")
                                                    .w_full(),
                                            ),
                                    ),
                                )
                                .child(Field::new().label_indent(false).child(self.speed.clone())),
                        ),
                ),
            );
        }

        let error =
            error.map(|message| Label::new(message).text_sm().text_color(cx.theme().danger));

        div().id("add-fields").p_4().child(
            v_flex()
                .gap_3()
                .when_some(error, |this, error| this.child(error))
                .child(form),
        )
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
            .gap_3()
            .child(Label::new("Review download").text_xl().font_semibold());
        if let Some(media) = media_label(state.offer.media_kind) {
            body = body.child(Label::new(media).text_sm().text_color(muted));
        }
        body = body
            .child(
                Field::new().label("Download URL").child(
                    Label::new(state.offer.url.clone())
                        .text_sm()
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
                        .gap_2()
                        .w_full()
                        .child(
                            div()
                                .flex_1()
                                .min_w_0()
                                .child(input_widget("browser-folder", &self.folder)),
                        )
                        .child(
                            div().debug_selector(|| "browser-browse".to_string()).child(
                                Button::new("browser-browse").label("Browse…").on_click(
                                    cx.listener(|this, _, window, cx| {
                                        window.focus(&this.folder.read(cx).focus_handle(cx), cx);
                                    }),
                                ),
                            ),
                        ),
                ),
            )
            .child(
                Label::new(file_size_label(state.offer.total_bytes))
                    .text_sm()
                    .text_color(muted),
            );
        for line in context_lines(state.offer.context_flags) {
            body = body.child(Label::new(line).text_sm().text_color(muted));
        }
        let error = state.error.clone().or_else(|| {
            state
                .duplicate
                .then(|| "This URL is already in the queue.".to_string())
        });

        div().id("browser-fields").p_4().child(
            v_flex()
                .gap_3()
                .child(body)
                .when_some(error, |this, error| {
                    this.child(Label::new(error).text_sm().text_color(cx.theme().danger))
                }),
        )
    }
}

// ---------------------------------------------------------------------------
// Details and delete-file confirmation
// ---------------------------------------------------------------------------

fn details_body(
    row: Option<&crate::model::DownloadRow>,
    details: Option<&DownloadDetails>,
    cx: &mut App,
) -> impl IntoElement {
    let muted = cx.theme().muted_foreground;
    let mut body = v_flex().gap_3().w_full();
    match row {
        Some(row) => {
            let eta = if row.has_v2 {
                crate::model::format_eta(row.eta_seconds)
            } else {
                "—".to_string()
            };
            for (label, value) in [
                ("Status", row.status.as_str().to_string()),
                ("URL", row.url.clone()),
                ("Destination", row.dest_path.clone()),
                (
                    "Progress",
                    format!("{:.1}%", row.progress.clamp(0.0, 1.0) * 100.0),
                ),
                (
                    "Transferred",
                    format!(
                        "{} / {}",
                        format_bytes(row.bytes_received),
                        format_bytes(row.total_bytes)
                    ),
                ),
                ("Speed", format!("{}/s", format_bytes(row.speed_bps))),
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
                Label::new("This download is no longer in the list.")
                    .text_sm()
                    .text_color(muted),
            );
        }
    }

    if let Some(details) = details {
        let mut options = vec![
            ("Speed limit", format!("{} B/s", details.speed_limit_bps)),
            ("Cookie", details.cookie.clone()),
            ("Referrer", details.referrer.clone()),
            ("Extra headers", details.extra_headers.clone()),
            ("Expected SHA-256", details.expected_sha256.clone()),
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
            Label::new("Request options are unavailable.")
                .text_sm()
                .text_color(muted),
        );
    }

    div().id("details-fields").p_4().child(body)
}

fn detail_line(label: &'static str, value: &str, cx: &App) -> Div {
    let muted = cx.theme().muted_foreground;
    let foreground = cx.theme().foreground;
    v_flex()
        .gap_1()
        .child(
            Label::new(label)
                .text_sm()
                .font_semibold()
                .text_color(muted),
        )
        .child(
            Label::new(value.to_string())
                .text_sm()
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
    let name = trimmed.rsplit('/').next().unwrap_or(trimmed);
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

fn destination_path(folder: &str, url: &str) -> String {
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
fn optional(value: &str) -> Option<String> {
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
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.update(|window, cx| window.click("close", cx));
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
    fn add_bandwidth_control_validates_decimal_input(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update_in(cx, |view, window, cx| view.open_add_download(window, cx));
        draw(cx);
        cx.simulate_input("https://example.com/file.zip");
        click(cx, "add-toggle-advanced");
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
            view.model.downloads.dialogs.add.sha256 = "abc123".to_string();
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
        click(cx, "add-download-submit");

        view.read_with(cx, |view, _| {
            assert!(!view.model.downloads.dialogs.is_open(Dialog::AddDownload));
            assert!(view.dialog_error.is_none());

            let add = &view.model.downloads.dialogs.add;
            assert!(add.url.is_empty());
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
