//! One command policy for the toolbar, row menu, and keyboard bindings.
//!
//! Every row command's label, icon, enabled state, and destructive treatment
//! is derived here from the row model. The toolbar buttons, both row menu
//! entry points, and the list key bindings dispatch through the same policy,
//! so a command cannot be enabled in one surface and disabled in another.

use super::dialogs::{destination_path, optional};
use crate::ipc::{AddOptions, AddOutcome, IpcClient};
use crate::model::{DownloadRow, DraftError, ManifestChoice, Status, direct_manifest_kind};
use gpui_kit::assets::IconName;
use gpui_kit::component::{WindowExt as _, notification::Notification};
use gpui_kit::{AppContext as _, Context, Window};
use std::path::Path;

use super::RootView;

/// Actions offered by the row command policy.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum RowCommand {
    Open,
    Pause,
    Resume,
    Retry,
    Redownload,
    OpenFolder,
    CopyUrl,
    Details,
    RefreshUrl,
    Cancel,
    Remove,
    DeleteFile,
}

/// One command as it should appear on every surface for a given row.
#[derive(Clone, Copy, Debug)]
pub(super) struct RowCommandSpec {
    pub command: RowCommand,
    pub label: &'static str,
    pub icon: IconName,
    pub enabled: bool,
    pub danger: bool,
    /// The menu draws a separator before this item.
    pub separator_before: bool,
}

/// Build the row's commands in display order. Kept pure so the enable rules
/// can be asserted without a window.
pub(super) fn row_commands(row: &DownloadRow) -> Vec<RowCommandSpec> {
    let done = row.status.is_done();
    let paused = row.status == Status::Paused;
    let active = row.status == Status::Active;
    let manifest = direct_manifest_kind(&row.url).is_some();
    let removable = !active;

    let mut items = Vec::with_capacity(8);
    if done {
        items.push(command(
            RowCommand::Open,
            "Open",
            IconName::ExternalLink,
            true,
        ));
        items.push(command(
            RowCommand::OpenFolder,
            "Open folder",
            IconName::FolderOpen,
            true,
        ));
    } else if row.can_pause() {
        items.push(command(RowCommand::Pause, "Pause", IconName::Pause, true));
    } else if paused {
        items.push(command(RowCommand::Resume, "Resume", IconName::Play, true));
    } else {
        items.push(command(
            RowCommand::Redownload,
            "Re-download",
            IconName::RotateCcw,
            true,
        ));
    }
    if done {
        items.push(command(
            RowCommand::Redownload,
            "Re-download",
            IconName::RotateCcw,
            true,
        ));
    } else {
        items.push(command(
            RowCommand::CopyUrl,
            "Copy URL",
            IconName::Copy,
            true,
        ));
    }
    items.push(command(
        RowCommand::Details,
        "Show details",
        IconName::Info,
        true,
    ));
    items.push(command(
        RowCommand::RefreshUrl,
        if manifest {
            "Refresh Manifest Address…"
        } else {
            "Refresh Download Address…"
        },
        IconName::RefreshCw,
        paused || matches!(row.status, Status::Error | Status::Expired) || (active && manifest),
    ));
    if row.can_pause() || paused {
        items.push(command(
            RowCommand::Cancel,
            "Cancel",
            IconName::CircleX,
            true,
        ));
    }
    items.push(command(
        RowCommand::Remove,
        "Remove from list",
        IconName::ListX,
        removable,
    ));
    if done {
        items.push(RowCommandSpec {
            danger: true,
            ..command(RowCommand::DeleteFile, "Delete file", IconName::Trash, true)
        });
    }
    if let Some(item) = items
        .iter_mut()
        .find(|item| matches!(item.command, RowCommand::Cancel | RowCommand::Remove))
    {
        item.separator_before = true;
    }
    items
}

/// The spec for one command, if the row status offers it at all.
pub(super) fn command_spec(row: &DownloadRow, command: RowCommand) -> Option<RowCommandSpec> {
    row_commands(row)
        .into_iter()
        .find(|spec| spec.command == command)
}

/// Whether `command` is offered and enabled for `row`. The toolbar and the
/// keyboard bindings use this instead of duplicating status rules.
pub(super) fn command_enabled(row: Option<&DownloadRow>, command: RowCommand) -> bool {
    row.and_then(|row| command_spec(row, command))
        .is_some_and(|spec| spec.enabled)
}

fn command(
    command: RowCommand,
    label: &'static str,
    icon: IconName,
    enabled: bool,
) -> RowCommandSpec {
    RowCommandSpec {
        command,
        label,
        icon,
        enabled,
        danger: false,
        separator_before: false,
    }
}

pub(super) const BULK_COMMANDS: [(RowCommand, &str, IconName); 5] = [
    (RowCommand::Resume, "Resume / Start", IconName::Play),
    (RowCommand::Pause, "Pause", IconName::Pause),
    (RowCommand::Retry, "Retry", IconName::RotateCcw),
    (RowCommand::OpenFolder, "Open folder", IconName::FolderOpen),
    (RowCommand::Remove, "Remove", IconName::Trash),
];

impl RootView {
    /// Validates the draft, enqueues it through the daemon, then resets the
    /// form. In preview mode (no daemon) it falls back to a local row.
    pub(crate) fn submit_add_download(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if self.manifest_submission.is_some()
            || !self
                .model
                .downloads
                .dialogs
                .is_open(crate::model::Dialog::AddDownload)
        {
            return;
        }
        let add = &self.model.downloads.dialogs.add;
        let manifest_choice = add.current_manifest_choice();
        if matches!(manifest_choice, Some(ManifestChoice::Probing)) {
            return;
        }
        match add.validate() {
            Ok(speed_limit) => {
                let url = add.url.clone();
                let dest_path = destination_path(&add.folder, &url);
                let options = AddOptions {
                    mirrors: add.mirror_urls().expect("validated add draft"),
                    expected_sha256: optional(&add.sha256),
                    speed_limit_bps: speed_limit,
                    queue_id: add.queue_id,
                    category_id: add.category_id,
                    auto_directory: !add.folder_explicit,
                    ..add.request_context()
                };

                if let Some(ManifestChoice::Selected(selection)) = manifest_choice.cloned()
                    && self.live
                {
                    self.dialog_error = None;
                    let request = cx.background_spawn({
                        let (url, dest_path) = (url.clone(), dest_path.clone());
                        async move {
                            IpcClient::connect_for_manifest()?
                                .add_manifest(&url, &dest_path, &options, &selection)
                        }
                    });
                    self.manifest_submission = Some(cx.spawn_in(window, async move |root, cx| {
                        let outcome = request.await;
                        let _ = root.update_in(cx, |root, window, cx| {
                            root.manifest_submission = None;
                            match outcome {
                                Ok(outcome) => {
                                    root.complete_add(Some(outcome), url, dest_path, true, window, cx);
                                }
                                Err(_) => {
                                    root.dialog_error = Some("Could not submit the manifest. Check the daemon connection and try again.".into());
                                    cx.notify();
                                }
                            }
                        });
                    }));
                } else {
                    let outcome = match self.daemon.as_mut() {
                        Some(daemon) => match daemon.add_download(&url, &dest_path, &options, true)
                        {
                            Ok(outcome) => Some(outcome),
                            Err(_) => {
                                self.model.connected = false;
                                None
                            }
                        },
                        None => None,
                    };
                    self.complete_add(outcome, url, dest_path, false, window, cx);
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

    fn complete_add(
        &mut self,
        outcome: Option<AddOutcome>,
        url: String,
        dest_path: String,
        manifest: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        match outcome {
            Some(outcome) if outcome.is_duplicate() => {
                self.dialog_error = Some("This URL is already in the download queue.".into());
            }
            Some(outcome) if outcome.result.is_ok() => {
                if outcome.id != 0 {
                    self.show_new_download(outcome.id, url, dest_path, window, cx);
                }
                self.finish_add_success();
                window.close_dialog(cx);
            }
            Some(_) => {
                self.dialog_error = Some(if manifest {
                    "Could not queue these tracks. Check the combination or probe the manifest again."
                } else {
                    "The daemon rejected the download."
                }.into());
            }
            None if self.live => {
                self.dialog_error = Some("Could not reach the daemon.".into());
            }
            None => {
                let id = self.next_local_id();
                self.show_new_download(id, url, dest_path, window, cx);
                self.finish_add_success();
                window.close_dialog(cx);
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

    pub(super) fn save_settings(&mut self, cx: &mut Context<Self>) -> bool {
        if !self.settings_dirty() {
            return false;
        }
        self.settings_saved = None;
        let config = match self.settings.to_request_config() {
            Ok(config) => config,
            Err(error) => {
                self.settings_message = Some(error);
                cx.notify();
                return false;
            }
        };

        let Some(daemon) = self.daemon.as_mut() else {
            self.settings_message = Some(
                "The daemon is not connected; settings were not saved. Try again when it reconnects."
                    .to_string(),
            );
            cx.notify();
            return false;
        };
        let request = crate::config::config_request(self.config_version, config);
        match daemon.config_set(&request) {
            Ok(response) => match crate::config::parse_config_response(&response) {
                Ok((version, settings)) => {
                    self.config_version = version;
                    self.settings = settings;
                    self.watch_clipboard(self.settings.clipboard_monitor, cx);
                    self.settings_original = Some(self.settings.clone());
                    self.apply_theme(cx);
                    self.model.default_folder = self.settings.default_directory.clone();
                    let add = &mut self.model.downloads.dialogs.add;
                    add.folder = self.settings.default_directory.clone();
                    add.folder_explicit = false;
                    self.settings_message = None;
                    self.show_settings_saved(cx);
                    cx.notify();
                    return true;
                }
                Err(error) => self.settings_message = Some(error),
            },
            Err(error) => {
                self.settings_message = Some(format!("Could not save settings: {error}"));
            }
        }
        cx.notify();
        false
    }

    pub(super) fn assign_category(
        &mut self,
        category: u32,
        ids: &[u32],
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let max_ids = crate::ipc::MAX_FRAME_SIZE as usize / size_of::<u32>() - 1;
        for batch in ids.chunks(max_ids) {
            let assigned = match self.daemon.as_mut() {
                Some(daemon) => daemon
                    .assign_category(category, batch)
                    .is_ok_and(|result| result.is_ok()),
                None => !self.live,
            };
            if !assigned {
                window.push_notification(
                    Notification::error(
                        "Could not change the category for all selected downloads.",
                    ),
                    cx,
                );
                break;
            }
            self.model
                .downloads
                .apply_category_assignment(category, batch);
        }
        self.model.downloads.sync_selection();
        cx.notify();
    }

    pub(super) fn bulk_enabled(&self, id: u32, command: RowCommand) -> bool {
        self.pending_control(id).is_none()
            && self.model.downloads.row(id).is_some_and(|row| {
                if command == RowCommand::Retry {
                    matches!(row.status, Status::Error | Status::Expired)
                } else {
                    command_enabled(Some(row), command)
                }
            })
    }

    pub(super) fn bulk_targets<'a>(
        &'a self,
        ids: &'a [u32],
        command: RowCommand,
    ) -> impl Iterator<Item = u32> + 'a {
        ids.iter()
            .copied()
            .filter(move |&id| self.bulk_enabled(id, command))
    }

    pub(super) fn run_bulk_command(
        &mut self,
        ids: &[u32],
        command: RowCommand,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let ids: Vec<_> = self.bulk_targets(ids, command).collect();
        if command == RowCommand::Remove {
            self.open_bulk_remove(ids, window, cx);
            return;
        }
        let mut folders = std::collections::HashSet::new();
        for id in ids {
            if command == RowCommand::Retry {
                self.request_control(id, crate::model::TransferControl::Resume, window, cx);
            } else {
                if command == RowCommand::OpenFolder
                    && let Some(row) = self.model.downloads.row(id)
                    && let Some(folder) = Path::new(&row.dest_path).parent()
                    && !folders.insert(folder.to_owned())
                {
                    continue;
                }
                self.run_row_command(id, command, window, cx);
            }
        }
        cx.notify();
    }

    /// Run one command for `row_id`. Shared by the toolbar, the `...` menu,
    /// the right-click menu, and the list keyboard bindings; commands the
    /// policy disables are ignored even if a caller reaches this directly.
    pub(super) fn run_row_command(
        &mut self,
        row_id: u32,
        command: RowCommand,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.details = None;
        let Some(row) = self.model.downloads.row(row_id).cloned() else {
            cx.notify();
            return;
        };
        let Some(spec) = command_spec(&row, command) else {
            cx.notify();
            return;
        };
        if !spec.enabled || self.pending_control(row_id).is_some() {
            cx.notify();
            return;
        }
        self.row_cursor = Some(row_id);
        let position = self.queue_position();
        match command {
            RowCommand::Open => {
                crate::platform::open_path(&row.dest_path);
            }
            RowCommand::OpenFolder if self.live => {
                let reveal = cx.background_spawn(async move {
                    crate::platform::reveal_download(Path::new(&row.dest_path))
                });
                cx.spawn_in(window, async move |_, cx| {
                    if !reveal.await {
                        let _ = cx.update(|window, cx| {
                            window.push_notification(
                                Notification::error("Could not show the downloaded file."),
                                cx,
                            );
                        });
                    }
                })
                .detach();
            }
            RowCommand::OpenFolder => {}
            RowCommand::CopyUrl => {
                cx.write_to_clipboard(gpui_kit::ClipboardItem::new_string(row.url.clone()))
            }
            RowCommand::Pause => {
                self.request_control(row_id, crate::model::TransferControl::Pause, window, cx)
            }
            RowCommand::Resume | RowCommand::Retry => {
                self.request_control(row_id, crate::model::TransferControl::Resume, window, cx)
            }
            RowCommand::Cancel => {
                self.request_control(row_id, crate::model::TransferControl::Cancel, window, cx)
            }
            RowCommand::Redownload => self.redownload(&row, window, cx),
            RowCommand::RefreshUrl => super::refresh::open_address_refresh(
                row_id,
                direct_manifest_kind(&row.url).is_some(),
                window,
                cx,
            ),
            RowCommand::Details => {
                self.show_details(row_id, window, cx);
            }
            RowCommand::Remove => {
                self.defer_list_removals(&[row_id], window, cx);
            }
            RowCommand::DeleteFile => {
                self.open_delete_confirm(row_id, window, cx);
            }
        }
        self.restore_queue_position(position);
        cx.notify();
    }

    /// Queue the row's URL again with the same destination path.
    fn redownload(&mut self, row: &DownloadRow, window: &mut Window, cx: &mut Context<Self>) {
        let url = row.url.clone();
        let dest_path = row.dest_path.clone();
        let outcome = self
            .daemon
            .as_mut()
            .map(|daemon| daemon.add_download(&url, &dest_path, &AddOptions::default(), false));
        match outcome {
            Some(Ok(outcome)) if outcome.result.is_ok() && outcome.id != 0 => {
                self.show_new_download(outcome.id, url, dest_path, window, cx);
            }
            None if !self.live => {
                let id = self.next_local_id();
                self.show_new_download(id, url, dest_path, window, cx);
            }
            _ => {}
        }
    }
}

pub(super) fn confirm_browser_offer(
    client: &mut crate::ipc::IpcClient,
    model: &crate::offer::OfferModel,
    destination: &str,
    selection: &crate::ipc::browser::MediaSelection,
) -> crate::ipc::Result<crate::ipc::AddOutcome> {
    let id = model.offer.offer_id;
    if client.version() >= 23 {
        return client.browser_confirm_category(
            id,
            destination,
            model.is_v3().then_some(selection),
            model.category_id,
            model.auto_filename(),
            !model.folder_explicit,
        );
    }
    if model.is_v3() {
        client.browser_confirm_media(id, destination, selection)
    } else {
        client.browser_confirm(id, destination, model.auto_filename())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::Dialog;
    use gpui_kit::test::TestWindowExt as _;

    fn row(status: Status) -> DownloadRow {
        DownloadRow::new(7, 0, "https://example.com/a.zip", "/tmp/a.zip", status, 0.0)
    }

    fn labels(items: &[RowCommandSpec]) -> Vec<&'static str> {
        items.iter().map(|item| item.label).collect()
    }

    #[test]
    fn done_rows_offer_open_and_redownload() {
        let items = row_commands(&row(Status::Done));
        assert_eq!(
            labels(&items),
            [
                "Open",
                "Open folder",
                "Re-download",
                "Show details",
                "Refresh Download Address…",
                "Remove from list",
                "Delete file",
            ]
        );
        assert!(items[5].separator_before);
        assert!(items[6].danger, "delete file is destructive");
    }

    #[test]
    fn active_rows_pause_and_cannot_be_removed() {
        let items = row_commands(&row(Status::Active));
        assert_eq!(items[0].label, "Pause");
        assert_eq!(items[1].label, "Copy URL");
        assert!(!items[3].enabled, "refresh URL is disabled while active");
        assert_eq!(items[4].label, "Cancel");
        assert!(items[4].separator_before);
        assert!(!items[5].enabled, "remove is disabled while active");
    }

    #[test]
    fn active_manifest_rows_offer_address_refresh() {
        let mut manifest = row(Status::Active);
        manifest.url = "https://example.com/live.mpd?token=old".into();
        assert!(command_enabled(Some(&manifest), RowCommand::RefreshUrl));
        manifest.url = "https://example.com/file.zip?name=live.mpd".into();
        assert!(!command_enabled(Some(&manifest), RowCommand::RefreshUrl));
    }

    #[test]
    fn paused_rows_resume_and_cancel() {
        let items = row_commands(&row(Status::Paused));
        assert_eq!(items[0].label, "Resume");
        assert_eq!(items[4].label, "Cancel");
        assert!(items[5].enabled);
    }

    #[test]
    fn error_rows_can_redownload() {
        let items = row_commands(&row(Status::Error));
        assert_eq!(items[0].label, "Re-download");
        assert_eq!(items[1].label, "Copy URL");
        assert!(!items.iter().any(|item| item.label == "Cancel"));
    }

    #[test]
    fn policy_reports_shared_enable_rules() {
        let active = row(Status::Active);
        let paused = row(Status::Paused);
        let done = row(Status::Done);

        assert!(command_enabled(Some(&active), RowCommand::Pause));
        assert!(!command_enabled(Some(&active), RowCommand::Resume));
        assert!(command_enabled(Some(&active), RowCommand::Cancel));
        assert!(!command_enabled(Some(&active), RowCommand::DeleteFile));

        assert!(!command_enabled(Some(&paused), RowCommand::Pause));
        assert!(command_enabled(Some(&paused), RowCommand::Resume));
        assert!(command_enabled(Some(&paused), RowCommand::Cancel));

        assert!(!command_enabled(Some(&done), RowCommand::Pause));
        assert!(command_enabled(Some(&done), RowCommand::DeleteFile));
        assert!(!command_enabled(None, RowCommand::Pause));
    }

    #[test]
    fn only_completed_rows_offer_open_folder_and_delete_file() {
        for status in [
            Status::Active,
            Status::Queued,
            Status::Paused,
            Status::Canceled,
            Status::Error,
        ] {
            let row = row(status);
            assert!(command_spec(&row, RowCommand::OpenFolder).is_none());
            assert!(command_spec(&row, RowCommand::DeleteFile).is_none());
        }
        assert!(command_enabled(
            Some(&row(Status::Done)),
            RowCommand::OpenFolder
        ));
    }

    #[gpui_kit::test]
    fn list_keys_toggle_pause_through_the_policy(cx: &mut gpui_kit::TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.update(|window, cx| window.render_frame(cx));

        let row = cx.debug_bounds("download-2").expect("row is rendered");
        cx.simulate_click(row.center(), gpui_kit::Modifiers::none());
        cx.update(|window, cx| window.press("ctrl-p", cx));
        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .row(2)
                .unwrap()
                .status
                .clone()),
            Status::Paused
        );

        cx.update(|window, cx| window.press("ctrl-p", cx));
        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .row(2)
                .unwrap()
                .status
                .clone()),
            Status::Active
        );
    }

    #[gpui_kit::test]
    fn delete_key_follows_the_policy(cx: &mut gpui_kit::TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.update(|window, cx| window.render_frame(cx));

        // Active rows cannot delete their file: the key is a no-op.
        cx.update(|window, cx| window.click(("select-download", 2u32), cx));
        cx.update(|window, cx| window.press("delete", cx));
        assert!(!view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::DeleteConfirm)
        }));

        // Completed rows can.
        cx.update(|window, cx| {
            window.click(("select-download", 2u32), cx);
            window.click(("select-download", 1u32), cx);
        });
        cx.update(|window, cx| window.press("delete", cx));
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::DeleteConfirm)
        }));
    }
}
