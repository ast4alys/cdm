use std::{
    collections::HashMap,
    time::{Duration, Instant},
};

use crate::daemon::{DaemonClient, DaemonEvent, REFRESH_INTERVAL};
use crate::model::{
    AppModel, Category, DownloadRow, DownloadSort, FileTypeFilter, MAX_SEARCH_CHARS, Status,
    StatusFilter, Tab, TransferControl, default_download_folder,
};
use gpui_kit::component::{
    ActiveTheme as _, StyledExt as _, TITLE_BAR_HEIGHT, TitleBar, VirtualListScrollHandle,
    WindowExt as _,
    button::ButtonVariants as _,
    h_flex,
    input::{InputEvent, InputState},
    notification::Notification,
};
use gpui_kit::{
    ClipboardItem, Context, Entity, FocusHandle, Focusable as _, Render, ScrollStrategy,
    Subscription, Window, WindowButton, div, prelude::*,
};

use super::commands::{RowCommand, command_enabled};
use super::sidebar::SidebarTarget;
use super::{actions, dialogs, sidebar, statusbar, table, theme_bridge, tokens::*, toolbar};

/// Fast poll cadence for listener events; snapshots refresh less often.
const EVENT_POLL_INTERVAL: Duration = Duration::from_millis(50);
const STORAGE_REFRESH_INTERVAL: Duration = Duration::from_secs(30);

struct PendingControl {
    control: TransferControl,
    acknowledged: bool,
}

/// Root view: owns the app model, daemon client, search focus, and modal state.
pub struct RootView {
    pub(crate) model: AppModel,
    pub(crate) daemon: Option<DaemonClient>,
    history_loading: bool,
    pending_controls: HashMap<u32, PendingControl>,
    storage_refreshing: bool,
    telemetry: crate::model::telemetry::Telemetry,
    /// Search field state. The component owns editing, IME, selection, and the
    /// clear button; changes are mirrored into the model filter.
    search_input: Entity<InputState>,
    pub(super) search_expanded: bool,
    pub(super) drawer_open: bool,
    pub(super) drawer_trigger: FocusHandle,
    _search_subscription: Subscription,
    pub(crate) dialog_error: Option<String>,
    pub(super) manifest_submission: Option<gpui_kit::Task<()>>,
    pub(crate) settings: crate::config::UiSettings,
    /// Version of the settings snapshot last seen from the daemon; sent back
    /// with saves so a concurrent edit is rejected instead of overwritten.
    pub(crate) config_version: u64,
    pub(crate) settings_open: bool,
    pub(super) settings_view: Option<Entity<super::settings::SettingsDialog>>,
    pub(super) settings_original: Option<crate::config::UiSettings>,
    pub(crate) settings_message: Option<String>,
    pub(super) settings_saved: Option<gpui_kit::Task<()>>,
    clipboard_watch: Option<gpui_kit::Task<()>>,
    clipboard_offer: Option<String>,
    /// Last OS appearance seen by the window observer. `ui.theme = system`
    /// resolves against this value.
    pub(crate) system_is_dark: bool,
    pub(crate) browser_confirm: Option<dialogs::BrowserConfirmState>,
    /// Focus target for the navigable download list.
    pub(crate) list_focus: FocusHandle,
    pub(super) row_menu_focus: FocusHandle,
    pub(super) row_cursor: Option<u32>,
    list_row_height: f32,
    pub(super) url_drag_over: bool,
    pub(super) hovered_row: Option<u32>,
    /// Scroll position of the virtualized download list, retained across
    /// progress and snapshot notifications.
    pub(crate) list_scroll: VirtualListScrollHandle,
    /// Focus target for the navigable sidebar filter list.
    pub(crate) sidebar_focus: FocusHandle,
    /// Keyboard cursor inside the sidebar, kept by domain identity.
    pub(crate) sidebar_target: SidebarTarget,
    /// Download targeted by the delete-file confirmation.
    pub(crate) delete_confirm_id: Option<u32>,
    /// Persisted request options for the open details dialog, when fetched.
    pub(crate) details: Option<crate::ipc::DownloadDetails>,
    /// Whether this process should talk to a real daemon. Tests run from a
    /// mock model so they never touch the socket.
    pub(crate) live: bool,
    /// Latest version whose update banner the user dismissed.
    pub(crate) update_banner_dismissed: Option<String>,
    /// Whether the first frame has reported window scale and rem metrics.
    window_metrics_logged: bool,
    tiling_session: bool,
}

impl RootView {
    pub fn new(window: &mut Window, cx: &mut Context<Self>, tiling_session: bool) -> Self {
        let live = !cfg!(test);
        let system_is_dark = theme_bridge::appearance_is_dark(window.appearance());
        let (mut model, mut daemon) = if live {
            connect_live()
        } else {
            (AppModel::mock(), None)
        };
        let mut settings = crate::config::UiSettings::default();
        let mut config_version = 0;
        if let Some(client) = daemon.as_mut()
            && let Ok(response) = client.config_get()
            && let Ok((version, loaded)) = crate::config::parse_config_response(&response)
        {
            settings = loaded;
            config_version = version;
        }
        model.default_folder = settings.default_directory.clone();
        tracing::info!(
            version = env!("CDM_VERSION"),
            daemon_connected = daemon.is_some(),
            "cdm-gui started"
        );
        if daemon.is_none() {
            tracing::warn!("startup could not connect to the daemon; retrying in the background");
        }
        let search_input =
            cx.new(|cx| InputState::new(window, cx).placeholder("Search downloads…"));
        let search_subscription = cx.subscribe_in(
            &search_input,
            window,
            |this, input: &Entity<InputState>, event: &InputEvent, window, cx| {
                if matches!(event, InputEvent::Change) {
                    this.sync_search(input, window, cx);
                }
            },
        );
        let mut view = Self {
            model,
            daemon,
            history_loading: false,
            pending_controls: HashMap::new(),
            storage_refreshing: false,
            telemetry: Default::default(),
            search_input,
            search_expanded: false,
            drawer_open: false,
            drawer_trigger: cx.focus_handle(),
            _search_subscription: search_subscription,
            dialog_error: None,
            manifest_submission: None,
            settings,
            config_version,
            settings_open: false,
            settings_view: None,
            settings_original: None,
            settings_message: None,
            settings_saved: None,
            clipboard_watch: None,
            clipboard_offer: None,
            system_is_dark,
            browser_confirm: None,
            list_focus: cx.focus_handle(),
            row_menu_focus: cx.focus_handle(),
            row_cursor: None,
            list_row_height: ROW,
            url_drag_over: false,
            hovered_row: None,
            list_scroll: VirtualListScrollHandle::new(),
            sidebar_focus: cx.focus_handle(),
            sidebar_target: SidebarTarget::Status(StatusFilter::All),
            delete_confirm_id: None,
            details: None,
            live,
            update_banner_dismissed: None,
            window_metrics_logged: false,
            tiling_session,
        };
        view.apply_theme(cx);
        cx.observe_window_appearance(window, |this, window, cx| {
            let system_is_dark = theme_bridge::appearance_is_dark(window.appearance());
            if this.system_is_dark != system_is_dark {
                this.system_is_dark = system_is_dark;
                this.apply_theme(cx);
                cx.notify();
            }
        })
        .detach();
        if view.live {
            view.watch_clipboard(view.settings.clipboard_monitor, cx);
            view.refresh_update_status();
            view.refresh_storage(cx);
            view.start_sync(cx);
        }
        view
    }

    /// Push the persisted theme setting into the global GPUI Kit theme.
    pub(crate) fn apply_theme(&mut self, cx: &mut Context<Self>) {
        theme_bridge::apply(
            crate::theme::ThemeId::from_text(&self.settings.theme),
            self.system_is_dark,
            cx,
        );
    }

    /// Mirror the search field into the model filter, enforcing the C buffer's
    /// 255-character cap on the component state as well.
    fn sync_search(
        &mut self,
        input: &Entity<InputState>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let value = input.read(cx).value();
        let capped: String = value.chars().take(MAX_SEARCH_CHARS).collect();
        if capped != value.as_ref() {
            let capped = capped.clone();
            input.update(cx, |state, cx| state.set_value(capped, window, cx));
        }
        self.model.downloads.filter.set_search(&capped);
        self.model.downloads.sync_selection();
        cx.notify();
    }

    pub(crate) fn on_add_download(
        &mut self,
        _: &actions::AddDownload,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.open_add_download(window, cx);
    }

    pub(crate) fn on_settings(
        &mut self,
        _: &actions::Settings,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.open_settings(window, cx);
    }

    fn on_focus_search(
        &mut self,
        _: &actions::FocusSearch,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.focus_search(window, cx);
    }

    /// Move keyboard focus into the search field for the Focus Search shortcut.
    pub(crate) fn focus_search(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.search_expanded = true;
        self.clear_selection();
        self.search_input
            .update(cx, |input, cx| input.focus(window, cx));
        cx.notify();
    }

    pub(crate) fn set_status_filter(&mut self, status: StatusFilter, cx: &mut Context<Self>) {
        self.model.downloads.filter.set_tab(Tab::All);
        self.model.downloads.filter.set_status(status);
        self.collection_changed(cx);
    }

    pub(crate) fn set_file_type_filter(
        &mut self,
        file_type: FileTypeFilter,
        cx: &mut Context<Self>,
    ) {
        self.model.downloads.filter.set_file_type(file_type);
        self.collection_changed(cx);
    }

    pub(super) fn clear_queue_query(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.model.downloads.filter.set_search("");
        self.model
            .downloads
            .filter
            .set_file_type(FileTypeFilter::AllTypes);
        self.search_input
            .update(cx, |input, cx| input.set_value("", window, cx));
        self.collection_changed(cx);
    }

    pub(super) fn toggle_drawer(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.drawer_open = !self.drawer_open;
        if self.drawer_open {
            self.sidebar_focus.focus(window, cx);
        } else {
            self.drawer_trigger.focus(window, cx);
        }
        cx.notify();
    }

    pub(crate) fn set_sort(&mut self, sort: DownloadSort, cx: &mut Context<Self>) {
        self.model.downloads.set_sort(sort);
        self.list_scroll.scroll_to_item(0, ScrollStrategy::Top);
        cx.notify();
    }

    fn collection_changed(&mut self, cx: &mut Context<Self>) {
        self.model.downloads.sync_selection();
        self.row_cursor = self.model.downloads.selected_id();
        self.list_scroll.scroll_to_item(0, ScrollStrategy::Top);
        cx.notify();
    }

    /// Insert and reveal a download as soon as the daemon accepts it.
    pub(super) fn show_new_download(
        &mut self,
        id: u32,
        url: String,
        dest_path: String,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let downloads = &mut self.model.downloads;
        downloads.add_local_row(id, url, dest_path);
        let filter = &downloads.filter;
        // A queued-only filter would hide this row as soon as the transfer starts.
        if filter.status() == StatusFilter::Queued || !filter.matches(&downloads.rows()[0]) {
            let clear_search = !filter.search().is_empty();
            downloads.filter = Default::default();
            self.sidebar_target = SidebarTarget::Status(StatusFilter::All);
            if clear_search {
                self.search_input
                    .update(cx, |input, cx| input.set_value("", window, cx));
            }
        }
        downloads.sync_selection();
        if let Some(index) = downloads.visible_rows().iter().position(|row| row.id == id) {
            self.list_scroll
                .scroll_to_item(index, ScrollStrategy::Nearest);
        }
    }

    fn on_diagnostics(
        &mut self,
        _: &actions::Diagnostics,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.copy_diagnostics(window, cx);
    }

    fn on_escape(&mut self, _: &actions::Escape, window: &mut Window, cx: &mut Context<Self>) {
        let client_width = f32::from(window.viewport_size().width);
        let compact = client_width
            - if client_width >= DRAWER_AT {
                SIDEBAR
            } else {
                0.
            }
            < COMPACT_AT;
        if window.has_active_dialog(cx) {
            self.dismiss_overlay(window, cx);
        } else if self.drawer_open && client_width < DRAWER_AT {
            self.toggle_drawer(window, cx);
        } else if self.settings_open {
            self.cancel_settings(window, cx);
        } else if compact && self.search_expanded {
            self.search_expanded = false;
            self.list_focus.focus(window, cx);
            cx.notify();
        } else if self
            .search_input
            .read(cx)
            .focus_handle(cx)
            .is_focused(window)
            && !self.model.downloads.filter.search().is_empty()
        {
            self.model.downloads.filter.set_search("");
            self.search_input
                .update(cx, |input, cx| input.set_value("", window, cx));
            self.collection_changed(cx);
        } else {
            self.clear_selection();
            cx.notify();
        }
    }

    /// Toggle the selected row between pause and resume. Which command applies
    /// comes from the shared row command policy, not from this handler.
    fn on_toggle_pause(
        &mut self,
        _: &actions::TogglePause,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let Some(row) = self
            .focused_row_id()
            .and_then(|id| self.model.downloads.row(id))
            .cloned()
        else {
            return;
        };
        let command = if command_enabled(Some(&row), RowCommand::Pause) {
            RowCommand::Pause
        } else if command_enabled(Some(&row), RowCommand::Resume) {
            RowCommand::Resume
        } else {
            return;
        };
        self.run_row_command(row.id, command, window, cx);
    }

    /// Delete the selected row's file, when the shared policy allows it.
    fn on_delete_selected(
        &mut self,
        _: &actions::DeleteSelected,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let ids = self.selected_ids();
        if ids.len() > 1 {
            self.open_bulk_remove(ids, window, cx);
        } else if let Some(id) = ids.first() {
            self.run_row_command(*id, RowCommand::DeleteFile, window, cx);
        }
    }

    /// Every sidebar destination in keyboard order.
    fn sidebar_targets(&self) -> Vec<SidebarTarget> {
        sidebar::STATUSES
            .into_iter()
            .map(SidebarTarget::Status)
            .chain(std::iter::once(SidebarTarget::Category(None)))
            .chain(
                self.model
                    .downloads
                    .categories()
                    .iter()
                    .map(|category| SidebarTarget::Category(Some(category.id))),
            )
            .chain([SidebarTarget::ManageQueues, SidebarTarget::Settings])
            .collect()
    }

    /// Keep the keyboard cursor valid.
    fn normalize_sidebar_target(&mut self) {
        let targets = self.sidebar_targets();
        if !targets.contains(&self.sidebar_target) {
            self.sidebar_target = SidebarTarget::Status(StatusFilter::All);
        }
    }

    /// Apply a sidebar filter, move the keyboard cursor onto it, and hand focus
    /// to the sidebar panel so arrows continue from the same place.
    pub(crate) fn activate_sidebar_target(
        &mut self,
        target: SidebarTarget,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if self.settings_open
            && let SidebarTarget::Category(category) = target
        {
            self.leave_settings(SidebarTarget::Category(category), window, cx);
            return;
        }
        self.sidebar_target = target;
        let drawer = target != SidebarTarget::ManageQueues
            && self.drawer_open
            && f32::from(window.viewport_size().width) < DRAWER_AT;
        if drawer {
            self.toggle_drawer(window, cx);
        }
        match target {
            SidebarTarget::Status(status) => {
                if self.settings_open {
                    self.leave_settings(target, window, cx);
                    return;
                }
                self.set_status_filter(status, cx);
            }
            SidebarTarget::Category(category) => {
                self.model.downloads.filter.set_category(category);
                self.collection_changed(cx);
            }
            SidebarTarget::Settings => {
                self.sidebar_focus.focus(window, cx);
                self.open_settings(window, cx);
                return;
            }
            SidebarTarget::ManageQueues => {
                self.sidebar_focus.focus(window, cx);
                self.open_queue_manager(window, cx);
                cx.notify();
                return;
            }
        }
        self.model.downloads.sync_selection();
        if !drawer {
            self.sidebar_focus.focus(window, cx);
        }
        cx.notify();
    }

    pub(super) fn clear_selection(&mut self) {
        self.model.downloads.select(None);
    }

    pub(super) fn focused_row_id(&self) -> Option<u32> {
        self.row_cursor.or(self.model.downloads.selected_id())
    }

    pub(super) fn is_row_selected(&self, id: u32) -> bool {
        self.model.downloads.is_selected(id)
    }

    pub(super) fn selected_ids(&self) -> Vec<u32> {
        self.model
            .visible_downloads()
            .into_iter()
            .filter(|row| self.is_row_selected(row.id))
            .map(|row| row.id)
            .collect()
    }

    pub(super) fn focus_row(&mut self, row_id: u32, window: &mut Window, cx: &mut Context<Self>) {
        self.row_cursor = Some(row_id);
        self.list_focus.focus(window, cx);
        cx.notify();
    }

    pub(super) fn toggle_row_selection(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(id) = self
            .focused_row_id()
            .or_else(|| self.model.visible_downloads().first().map(|row| row.id))
        else {
            return;
        };
        self.toggle_selection_at(id, window, cx);
    }

    pub(super) fn toggle_selection_at(
        &mut self,
        id: u32,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.row_cursor = Some(id);
        self.model.downloads.toggle_selection(id);
        self.list_focus.focus(window, cx);
        cx.notify();
    }

    pub(super) fn select_visible(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.model.downloads.select_visible();
        if self.row_cursor.is_none() {
            self.row_cursor = self.model.visible_downloads().first().map(|row| row.id);
        }
        self.list_focus.focus(window, cx);
        cx.notify();
    }

    pub(super) fn extend_selection_to(
        &mut self,
        id: u32,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if let Some(end) = self.model.downloads.select_range(id, self.row_cursor) {
            self.select_list_index(end, window, cx);
        }
    }

    pub(crate) fn select_list_index(
        &mut self,
        index: usize,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let rows = self.model.visible_downloads();
        let index = index.min(rows.len().saturating_sub(1));
        self.row_cursor = rows.get(index).map(|row| row.id);
        if self.row_cursor.is_some() {
            self.list_scroll
                .scroll_to_item(index, ScrollStrategy::Nearest);
        }
        self.list_focus.focus(window, cx);
        cx.notify();
    }

    fn stepped_index(&self, delta: isize) -> Option<usize> {
        let rows = self.model.visible_downloads();
        if rows.is_empty() {
            return None;
        }
        let current = self
            .focused_row_id()
            .and_then(|id| rows.iter().position(|row| row.id == id));
        Some(match current {
            Some(index) => index.saturating_add_signed(delta).min(rows.len() - 1),
            None if delta < 0 => rows.len() - 1,
            None => 0,
        })
    }

    pub(crate) fn step_list(&mut self, delta: isize, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(index) = self.stepped_index(delta) {
            self.select_list_index(index, window, cx);
        }
    }

    pub(super) fn extend_list(
        &mut self,
        delta: isize,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let id = self
            .stepped_index(delta)
            .and_then(|index| self.model.visible_downloads().get(index).map(|row| row.id));
        if let Some(id) = id {
            self.extend_selection_to(id, window, cx);
        }
    }

    pub(super) fn open_focused_row_menu(&self, window: &mut Window, cx: &mut Context<Self>) {
        if self.focused_row_id().is_some() {
            self.row_menu_focus.dispatch_action(
                &gpui_kit::component::menu::ShowContextMenu,
                window,
                cx,
            );
        }
    }

    /// Enter/double-click behavior: open a completed download, otherwise show
    /// its request details. The preview/test model never launches a desktop
    /// opener.
    pub(super) fn activate_focused_row(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let Some(row) = self
            .focused_row_id()
            .and_then(|id| self.model.downloads.row(id))
            .cloned()
        else {
            return;
        };
        if row.status.is_done() {
            if self.live {
                crate::platform::open_path(&row.dest_path);
            }
        } else {
            self.show_details(row.id, window, cx);
        }
        cx.notify();
    }

    fn step_sidebar(&mut self, delta: isize, window: &mut Window, cx: &mut Context<Self>) {
        let targets = self.sidebar_targets();
        if targets.is_empty() {
            return;
        }
        let current = targets
            .iter()
            .position(|target| *target == self.sidebar_target)
            .unwrap_or(0);
        let next = (current as isize + delta).rem_euclid(targets.len() as isize) as usize;
        self.sidebar_target = targets[next];
        self.sidebar_focus.focus(window, cx);
        cx.notify();
    }

    fn on_sidebar_next(
        &mut self,
        _: &actions::SidebarNext,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.step_sidebar(1, window, cx);
    }

    fn on_sidebar_prev(
        &mut self,
        _: &actions::SidebarPrev,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.step_sidebar(-1, window, cx);
    }

    fn on_sidebar_first(
        &mut self,
        _: &actions::SidebarFirst,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if let Some(first) = self.sidebar_targets().first().copied() {
            self.sidebar_target = first;
            self.sidebar_focus.focus(window, cx);
            cx.notify();
        }
    }

    fn on_sidebar_last(
        &mut self,
        _: &actions::SidebarLast,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if let Some(last) = self.sidebar_targets().last().copied() {
            self.sidebar_target = last;
            self.sidebar_focus.focus(window, cx);
            cx.notify();
        }
    }

    fn on_sidebar_activate(
        &mut self,
        _: &actions::SidebarActivate,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.activate_sidebar_target(self.sidebar_target, window, cx);
    }

    /// Adopt a daemon update status object.
    pub(crate) fn adopt_update_status(&mut self, value: &serde_json::Value) {
        if let Some(status) = crate::model::UpdateStatus::from_json(value) {
            if status.ready_to_install()
                && self.model.update.as_ref().is_some_and(|previous| {
                    previous.latest_version == status.latest_version && !previous.ready_to_install()
                })
            {
                self.update_banner_dismissed = None;
            }
            self.model.update = Some(status);
        }
    }

    pub(super) fn watch_clipboard(&mut self, enabled: bool, cx: &mut Context<Self>) {
        if !enabled {
            self.clipboard_watch = None;
            if self.clipboard_offer.take().is_some() {
                cx.notify();
            }
        } else if self.clipboard_watch.is_none() {
            let mut urls = crate::model::clipboard::ClipboardUrls::default();
            let baseline = cx.read_from_clipboard().and_then(|item| item.text());
            urls.observe(baseline.as_deref());
            self.clipboard_watch = Some(cx.spawn(async move |view, cx| {
                loop {
                    cx.background_executor().timer(Duration::from_secs(1)).await;
                    let result = view.update(cx, |view, cx| {
                        let text = cx.read_from_clipboard().and_then(|item| item.text());
                        if let Some(url) = urls.observe(text.as_deref()) {
                            view.clipboard_offer = Some(url);
                            cx.notify();
                        }
                    });
                    if result.is_err() {
                        break;
                    }
                }
            }));
        }
    }

    fn clipboard_prompt(&self, cx: &mut Context<Self>) -> Option<gpui_kit::Div> {
        self.clipboard_offer.as_ref()?;
        Some(
            h_flex()
                .flex_wrap()
                .flex_shrink_0()
                .gap_2()
                .px_4()
                .py_2()
                .border_b_1()
                .border_color(cx.theme().border)
                .child(Text::Body.style(div()).child("URL copied to clipboard"))
                .child(
                    div().debug_selector(|| "clipboard-review".into()).child(
                        super::components::button("clipboard-review")
                            .label("Review…")
                            .on_click(cx.listener(|view, _, window, cx| {
                                if !window.has_active_dialog(cx)
                                    && let Some(url) = view.clipboard_offer.clone()
                                {
                                    view.open_add_download_from_url(&url, window, cx);
                                }
                            })),
                    ),
                )
                .child(
                    super::components::button("clipboard-dismiss")
                        .ghost()
                        .label("Dismiss")
                        .on_click(cx.listener(|view, _, _, cx| {
                            view.clipboard_offer = None;
                            cx.notify();
                        })),
                ),
        )
    }

    /// Query the daemon's current update status (no network request).
    pub(crate) fn refresh_update_status(&mut self) {
        let result = self.daemon.as_mut().map(|daemon| daemon.update_status());
        if let Some(Ok(value)) = result {
            self.adopt_update_status(&value);
        }
    }

    pub(crate) fn install_update(&mut self, cx: &mut Context<Self>) {
        let response = self.daemon.as_mut().map(DaemonClient::update_apply);
        if let Some(status) = self.model.update.as_mut() {
            status.progress = 0;
            let error = match response {
                Some(Ok(value)) if value["ok"].as_bool() == Some(true) => None,
                Some(Ok(value)) => Some(
                    value["error"]
                        .as_str()
                        .unwrap_or("The daemon could not start the update.")
                        .to_string(),
                ),
                Some(Err(error)) => Some(error.to_string()),
                None => Some("Reconnect to the daemon and try again.".into()),
            };
            status.phase = if error.is_some() {
                "failed"
            } else {
                "checking"
            }
            .into();
            status.error = error.unwrap_or_default();
        }
        cx.notify();
    }

    /// Ask the daemon to run an update check. The GUI never touches the
    /// network itself; the daemon owns policy and the manifest fetch.
    pub(crate) fn check_for_updates(
        &mut self,
        force: bool,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let result = self
            .daemon
            .as_mut()
            .map(|daemon| daemon.update_check(force));
        let (message, failed) = match result {
            Some(Ok(value)) if value["ok"].as_bool() == Some(false) => (
                value["error"]
                    .as_str()
                    .unwrap_or("The daemon could not check for updates.")
                    .to_string(),
                true,
            ),
            Some(Ok(value)) => {
                self.adopt_update_status(&value);
                self.update_banner_dismissed = None;
                let message = self
                    .model
                    .update
                    .as_ref()
                    .map(crate::model::UpdateStatus::banner_text)
                    .unwrap_or_else(|| "The update check did not return a status.".to_string());
                (message, false)
            }
            Some(Err(error)) => (format!("Could not check for updates: {error}"), true),
            None => (
                "The daemon is not connected; try again when it reconnects.".to_string(),
                true,
            ),
        };
        if self.settings_open {
            self.settings_message = Some(message.clone());
        }
        if failed {
            window.push_notification(Notification::error(message), cx);
        } else if !self.settings_open {
            window.push_notification(Notification::info(message), cx);
        }
        cx.notify();
    }

    /// Hide the update banner for the current latest version.
    pub(crate) fn dismiss_update_banner(&mut self, cx: &mut Context<Self>) {
        if let Some(status) = self.model.update.as_ref()
            && !status.latest_version.is_empty()
        {
            self.update_banner_dismissed = Some(status.latest_version.clone());
        }
        cx.notify();
    }

    /// Poll the listener and refresh the snapshot on the daemon's 2 s cadence.
    /// Also retries the command connection while it is down, so a GUI started
    /// before the daemon recovers without a restart.
    fn start_sync(&self, cx: &mut Context<Self>) {
        cx.spawn(async move |this, cx| {
            let mut last_refresh = Instant::now();
            let mut last_storage_refresh = Instant::now();
            loop {
                cx.background_executor().timer(EVENT_POLL_INTERVAL).await;
                let scheduled = last_refresh.elapsed() >= REFRESH_INTERVAL;
                if scheduled {
                    last_refresh = Instant::now();
                }
                let result = this.update(cx, |this, cx| {
                    if last_storage_refresh.elapsed() >= STORAGE_REFRESH_INTERVAL {
                        last_storage_refresh = Instant::now();
                        this.refresh_storage(cx);
                    }
                    if scheduled && this.daemon.is_none() {
                        this.try_connect(cx);
                    }
                    let position = this.queue_position();
                    let (repaint, refresh) = this.pump_events(cx);
                    if scheduled || refresh {
                        this.refresh_snapshot(cx);
                    }
                    if scheduled
                        && this
                            .model
                            .update
                            .as_ref()
                            .is_some_and(|status| status.installing())
                    {
                        this.refresh_update_status();
                    }
                    if this
                        .model
                        .update
                        .as_ref()
                        .is_some_and(|status| status.phase == "restarting")
                    {
                        cx.quit();
                        return;
                    }
                    this.reconcile_controls();
                    if scheduled || repaint || refresh {
                        this.restore_queue_position(position);
                    }
                    if scheduled || repaint || refresh {
                        cx.notify();
                    }
                });
                if result.is_err() {
                    break;
                }
            }
        })
        .detach();
    }

    pub(super) fn queue_position(&self) -> (Option<(usize, u32)>, Option<usize>) {
        let offset = f32::from(-self.list_scroll.offset().y).max(0.);
        let index = (offset / self.list_row_height) as usize;
        let rows = self.model.visible_downloads();
        (
            rows.get(index).map(|row| (index, row.id)),
            self.focused_row_id()
                .and_then(|id| rows.iter().position(|row| row.id == id)),
        )
    }

    pub(super) fn restore_queue_position(
        &mut self,
        (anchor, focus): (Option<(usize, u32)>, Option<usize>),
    ) {
        let rows = self.model.visible_downloads();
        if let Some((old_index, id)) = anchor
            && let Some(index) = rows.iter().position(|row| row.id == id)
            && old_index != index
        {
            let mut offset = self.list_scroll.offset();
            offset.y -= gpui_kit::px((index as f32 - old_index as f32) * self.list_row_height);
            self.list_scroll.set_offset(offset);
        }
        if let Some(id) = self.row_cursor
            && !rows.iter().any(|row| row.id == id)
        {
            self.row_cursor = focus.and_then(|index| {
                rows.get(index.min(rows.len().saturating_sub(1)))
                    .map(|row| row.id)
            });
        }
    }

    pub(super) fn refresh_storage(&mut self, cx: &mut Context<Self>) {
        if !self.live || self.storage_refreshing {
            return;
        }
        self.storage_refreshing = true;
        let request = cx.background_spawn(async { crate::platform::read_storage() });
        cx.spawn(async move |view, cx| {
            let volumes = request.await;
            let _ = view.update(cx, |this, cx| {
                this.storage_refreshing = false;
                if this.model.storage.as_ref() != Some(&volumes) {
                    this.model.storage = Some(volumes);
                    cx.notify();
                }
            });
        })
        .detach();
    }

    /// Reconnect the command socket after a failed startup. Startup already
    /// attempted to spawn a daemon; retrying that here would launch a new
    /// process every poll interval if the daemon cannot start.
    fn try_connect(&mut self, cx: &mut Context<Self>) {
        let Ok(mut daemon) = DaemonClient::connect() else {
            return;
        };
        let saved_theme = self.settings.theme.clone();
        if let Ok(response) = daemon.config_get()
            && let Ok((version, settings)) = crate::config::parse_config_response(&response)
        {
            self.watch_clipboard(settings.clipboard_monitor, cx);
            self.settings = settings;
            self.config_version = version;
        }
        if self.settings.theme != saved_theme {
            self.apply_theme(cx);
        }
        self.model.default_folder = self.settings.default_directory.clone();
        if let Ok(page) = daemon.history() {
            let rows = page
                .rows
                .iter()
                .map(|record| DownloadRow::from_record(record, record.category_id))
                .collect::<Vec<_>>();
            self.model.downloads.apply_snapshot(rows);
        }
        if let Ok(queues) = daemon.queues() {
            self.model.downloads.apply_queues(queues);
        }
        if let Ok(records) = daemon.categories() {
            let categories = records
                .iter()
                .map(Category::from_record)
                .collect::<Vec<_>>();
            self.model.downloads.apply_categories(categories);
        }
        self.model.downloads.sync_selection();
        self.normalize_sidebar_target();
        self.model.connected = true;
        self.daemon = Some(daemon);
        self.refresh_update_status();
    }

    /// Apply queued listener events. Returns `(repaint, refresh)`: whether the
    /// view changed, and whether the snapshot must be reloaded from the daemon.
    fn pump_events(&mut self, cx: &mut Context<Self>) -> (bool, bool) {
        let mut events = Vec::new();
        if let Some(daemon) = self.daemon.as_ref() {
            while let Some(event) = daemon.try_recv() {
                events.push(event);
            }
        }

        let mut repaint = false;
        let mut refresh = false;
        let now = Instant::now();
        for event in events {
            if let DaemonEvent::Progress(progress) = event {
                repaint |= self
                    .telemetry
                    .receive(&mut self.model.downloads, progress, now);
                continue;
            }
            repaint = true;
            match event {
                DaemonEvent::Connected => {
                    self.model.connected = true;
                    refresh = true;
                }
                DaemonEvent::Disconnected => {
                    self.model.connected = false;
                    self.telemetry.clear();
                }
                DaemonEvent::Status {
                    id,
                    status,
                    progress,
                } => {
                    if self.model.downloads.row(id).is_some_and(|row| row.has_v2) {
                        if let Some(status) = status.as_deref().filter(|status| !status.is_empty())
                        {
                            let status = Status::parse(status);
                            if status != Status::Active {
                                self.telemetry.remove(id);
                            }
                            self.model.downloads.apply_optimistic(id, status);
                        }
                    } else {
                        self.model
                            .downloads
                            .apply_status_update(id, status.as_deref(), progress);
                    }
                    refresh |= id == 0;
                }
                DaemonEvent::Progress(_) => unreachable!("handled before immediate events"),
                DaemonEvent::HistoryChanged => refresh = true,
                DaemonEvent::Removed(id) => {
                    self.telemetry.remove(id);
                    self.model.downloads.remove_row(id);
                }
                DaemonEvent::CategoriesChanged => {
                    self.refresh_categories();
                    refresh = true;
                }
                DaemonEvent::ConfigChanged(value) => {
                    // Do not clobber fields the user is editing; a save from
                    // this dialog will then hit the daemon's version check.
                    if let Ok((version, settings)) = crate::config::parse_config_response(&value) {
                        self.watch_clipboard(settings.clipboard_monitor, cx);
                        if !self.settings_open {
                            let saved_theme = self.settings.theme.clone();
                            self.settings = settings;
                            self.config_version = version;
                            self.model.default_folder = self.settings.default_directory.clone();
                            if self.settings.theme != saved_theme {
                                self.apply_theme(cx);
                            }
                        }
                    }
                    self.refresh_categories();
                    self.refresh_update_status();
                }
                DaemonEvent::UpdateAvailable(value) => {
                    self.adopt_update_status(&value);
                }
                DaemonEvent::QueuesChanged => {
                    if let Some(Ok(queues)) = self.daemon.as_mut().map(DaemonClient::queues) {
                        self.model.downloads.apply_queues(queues);
                        repaint = true;
                    }
                }
            }
        }
        repaint |= self.telemetry.flush(&mut self.model.downloads, now);
        self.model.downloads.sync_selection();
        (repaint, refresh)
    }

    /// Replace the download list with a fresh daemon snapshot.
    pub(super) fn refresh_snapshot(&mut self, cx: &mut Context<Self>) {
        if self.daemon.is_none() || self.history_loading {
            return;
        }
        self.history_loading = true;
        let task = cx.background_spawn(async {
            let page = crate::ipc::IpcClient::connect()?.history()?;
            Ok::<_, crate::ipc::IpcError>(
                page.rows
                    .iter()
                    .map(|row| DownloadRow::from_record(row, row.category_id))
                    .collect::<Vec<_>>(),
            )
        });
        cx.spawn(async move |view, cx| {
            let result = task.await;
            let _ = view.update(cx, |view, cx| {
                view.history_loading = false;
                view.model.connected = result.is_ok();
                if let Ok(rows) = result {
                    let position = view.queue_position();
                    view.model.downloads.apply_snapshot(rows);
                    view.model.downloads.sync_selection();
                    view.reconcile_controls();
                    view.restore_queue_position(position);
                }
                cx.notify();
            });
        })
        .detach();
        if self.model.update.is_none() {
            self.refresh_update_status();
        }
    }

    /// Reload the category table after `CATS_CHANGED`.
    pub(super) fn refresh_categories(&mut self) {
        let result = self.daemon.as_mut().map(|daemon| daemon.categories());
        if let Some(Ok(records)) = result {
            let categories = records
                .iter()
                .map(Category::from_record)
                .collect::<Vec<_>>();
            self.model.downloads.apply_categories(categories);
            self.normalize_sidebar_target();
        }
    }

    pub(super) fn pending_control(&self, id: u32) -> Option<TransferControl> {
        self.pending_controls
            .get(&id)
            .map(|pending| pending.control)
    }

    fn reconcile_controls(&mut self) {
        self.pending_controls.retain(|id, pending| {
            !pending.acknowledged
                || self
                    .model
                    .downloads
                    .row(*id)
                    .is_some_and(|row| pending.control.awaiting_status(&row.status))
        });
    }

    pub(super) fn request_control(
        &mut self,
        id: u32,
        control: TransferControl,
        window: &Window,
        cx: &mut Context<Self>,
    ) {
        if !self.live {
            let status = match control {
                TransferControl::Pause => Status::Paused,
                TransferControl::Resume => Status::Active,
                TransferControl::Cancel => Status::Canceled,
            };
            self.model.downloads.apply_optimistic(id, status);
            self.model.downloads.sync_selection();
            return;
        }

        self.pending_controls.insert(
            id,
            PendingControl {
                control,
                acknowledged: false,
            },
        );
        let request =
            cx.background_spawn(async move { crate::daemon::control_download(id, control) });
        cx.spawn_in(window, async move |view, cx| {
            let result = request.await;
            let _ = cx.update(|window, cx| {
                let _ = view.update(cx, |this, cx| {
                    if result.is_ok_and(|reply| reply.is_ok()) {
                        if let Some(pending) = this.pending_controls.get_mut(&id) {
                            pending.acknowledged = true;
                        }
                        this.reconcile_controls();
                    } else {
                        this.pending_controls.remove(&id);
                        window
                            .push_notification(Notification::error(control.failure_message()), cx);
                    }
                    cx.notify();
                });
            });
        })
        .detach();
    }

    /// Fetch the request options the details dialog shows. Missing daemon or a
    /// failed request simply leaves the row-only view in place.
    pub(crate) fn load_details(&mut self, id: u32) {
        self.details = self
            .daemon
            .as_mut()
            .and_then(|daemon| daemon.details_with_mirrors(id).ok().flatten());
    }

    /// Copy support diagnostics: version, connection state, log location, and
    /// the tail of this process's log. No download URLs or settings values.
    pub(crate) fn copy_diagnostics(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let text = crate::logging::diagnostics(
            self.daemon.is_some() && self.model.connected,
            self.daemon.as_ref().map(DaemonClient::protocol_version),
            self.config_version,
            self.model.downloads.rows().len(),
        );
        cx.write_to_clipboard(ClipboardItem::new_string(text));
        window.push_notification(
            Notification::success("Diagnostics copied to the clipboard."),
            cx,
        );
        tracing::info!("diagnostics copied to clipboard");
    }

    /// Closes the topmost component dialog, if one is open. GPUI Kit's own
    /// dialog handles Escape; this is the app-level fallback for a key action
    /// that reaches the window root first.
    pub(crate) fn dismiss_overlay(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if window.has_active_dialog(cx) {
            if self.browser_confirm.is_some() {
                self.close_browser_confirm(cx);
            } else if self
                .model
                .downloads
                .dialogs
                .is_open(crate::model::Dialog::DeleteConfirm)
            {
                self.cancel_delete_confirm(cx);
            } else if self.model.downloads.dialogs.active.is_some() {
                self.model.downloads.dialogs.close();
                self.model.downloads.dialogs.details_id = None;
                self.delete_confirm_id = None;
                self.details = None;
                self.dialog_error = None;
                cx.notify();
            }
            window.close_dialog(cx);
            return;
        }
        if self.settings_open {
            self.close_settings(cx);
            return;
        }
        if self.browser_confirm.is_some() {
            self.close_browser_confirm(cx);
            return;
        }
        if self.model.downloads.dialogs.active.is_some() {
            self.model.downloads.dialogs.close();
            self.model.downloads.dialogs.details_id = None;
            self.delete_confirm_id = None;
            self.details = None;
            self.dialog_error = None;
            cx.notify();
        }
    }

    /// Open the platform folder picker and hand the chosen path to `on_pick`.
    pub(super) fn pick_folder(
        &mut self,
        prompt: &'static str,
        focus: FocusHandle,
        window: &mut Window,
        cx: &mut Context<Self>,
        on_pick: impl Fn(&mut Self, String) + 'static,
    ) {
        let view = cx.entity();
        super::forms::pick_folder(prompt, focus, window, cx, move |path, _, cx| {
            if let Some(path) = path {
                view.update(cx, |this, cx| {
                    on_pick(this, path);
                    cx.notify();
                });
            }
        });
    }

    pub(crate) fn pick_add_folder(
        &mut self,
        focus: FocusHandle,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.pick_folder("Choose download folder", focus, window, cx, |this, path| {
            if this
                .model
                .downloads
                .dialogs
                .is_open(crate::model::Dialog::AddDownload)
            {
                let add = &mut this.model.downloads.dialogs.add;
                add.folder = path;
                add.folder_explicit = true;
            } else if let Some(offer) = &mut this.browser_confirm {
                offer.folder = path;
            }
        });
    }

    pub(crate) fn pick_settings_directory(
        &mut self,
        focus: FocusHandle,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        self.pick_folder(
            "Choose default download directory",
            focus,
            window,
            cx,
            |this, path| {
                if this.settings_open {
                    this.settings.default_directory = path;
                }
            },
        );
    }
}

/// Build the initial model from the live daemon. When no daemon answers the
/// model is empty and marked disconnected; the sync loop retries the socket.
fn connect_live() -> (AppModel, Option<DaemonClient>) {
    let mut app = AppModel {
        default_folder: default_download_folder(),
        ..AppModel::default()
    };
    match DaemonClient::connect_or_start() {
        Ok(mut daemon) => {
            if let Ok(page) = daemon.history() {
                let rows = page
                    .rows
                    .iter()
                    .map(|record| DownloadRow::from_record(record, record.category_id))
                    .collect::<Vec<_>>();
                app.downloads.apply_snapshot(rows);
            }
            if let Ok(queues) = daemon.queues() {
                app.downloads.apply_queues(queues);
            }
            if let Ok(records) = daemon.categories() {
                let categories = records
                    .iter()
                    .map(Category::from_record)
                    .collect::<Vec<_>>();
                app.downloads.apply_categories(categories);
            }
            app.connected = true;
            (app, Some(daemon))
        }
        Err(error) => {
            tracing::warn!("could not connect to the daemon: {error}");
            app.connected = false;
            (app, None)
        }
    }
}

fn main_title_bar(window: &Window, cx: &gpui_kit::App) -> TitleBar {
    use gpui_kit::assets::IconName;

    // GNOME's button layout can omit minimize and maximize. Fill in supported
    // controls that GPUI Kit's title bar leaves out of the desktop layout.
    let missing = crate::platform::missing_client_window_buttons(window, cx);
    let maximized = window.is_maximized();
    let buttons = missing.into_iter().map(|button| {
        let (label, icon) = match button {
            WindowButton::Minimize => ("Minimize", IconName::WindowMinimize),
            WindowButton::Maximize if maximized => ("Restore", IconName::WindowRestore),
            WindowButton::Maximize => ("Maximize", IconName::WindowMaximize),
            WindowButton::Close => ("Close", IconName::WindowClose),
        };
        super::components::icon_target(button.id(), icon, label, true).on_click(
            move |_, window, _| match button {
                WindowButton::Minimize => window.minimize_window(),
                WindowButton::Maximize => window.zoom_window(),
                WindowButton::Close => window.remove_window(),
            },
        )
    });
    TitleBar::new().child(
        h_flex()
            .size_full()
            .justify_between()
            .child(Text::Action.style(div()).child("CDM"))
            .child(h_flex().children(buttons)),
    )
}

impl Render for RootView {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        // GPUI Kit's Root applies the theme's base font as the window rem
        // before this first frame, so report the geometry text actually uses.
        if !self.window_metrics_logged {
            self.window_metrics_logged = true;
            tracing::info!(
                display = crate::platform::display_backend(),
                scale_factor = window.scale_factor(),
                rem_size = %window.rem_size(),
                "window metrics"
            );
        }
        let client_width = f32::from(window.viewport_size().width);
        let has_sidebar = client_width >= DRAWER_AT;
        let main_width = if has_sidebar {
            client_width - SIDEBAR
        } else {
            client_width
        };
        self.list_row_height = table::row_height(main_width);
        let background = cx.theme().background;
        let foreground = cx.theme().foreground;
        let font_family = cx.theme().font_family.clone();
        let font_size = cx.theme().font_size;
        let draws_title_bar = crate::platform::draws_main_titlebar(window, self.tiling_session);
        div()
            .relative()
            .size_full()
            .v_flex()
            .bg(background)
            .text_color(foreground)
            .font_family(font_family)
            .text_size(font_size)
            .key_context(actions::ROOT_CONTEXT)
            .on_action(cx.listener(Self::on_add_download))
            .on_action(cx.listener(Self::on_settings))
            .on_action(cx.listener(Self::on_focus_search))
            .on_action(cx.listener(Self::on_diagnostics))
            .on_action(cx.listener(Self::on_escape))
            .on_action(cx.listener(Self::on_sidebar_next))
            .on_action(cx.listener(Self::on_sidebar_prev))
            .on_action(cx.listener(Self::on_sidebar_first))
            .on_action(cx.listener(Self::on_sidebar_last))
            .on_action(cx.listener(Self::on_sidebar_activate))
            .on_action(cx.listener(Self::on_toggle_pause))
            .on_action(cx.listener(Self::on_delete_selected))
            .when(draws_title_bar, |shell| {
                shell.child(main_title_bar(window, cx))
            })
            .child(
                h_flex()
                    .id("workspace")
                    .items_stretch()
                    .flex_1()
                    .min_h_0()
                    .debug_selector(|| "workspace".to_string())
                    .when(has_sidebar, |workspace| {
                        workspace.child(sidebar::sidebar(self, false, window, cx))
                    })
                    .child(
                        div()
                            .v_flex()
                            .flex_1()
                            .min_w_0()
                            .min_h_0()
                            .children(self.settings_view.clone())
                            .when(self.settings_view.is_none(), |pane| {
                                pane.child(toolbar::topbar(
                                    self,
                                    &self.search_input,
                                    main_width,
                                    client_width,
                                    cx,
                                ))
                                .children(super::update::update_banner(
                                    &self.model,
                                    self.update_banner_dismissed.as_deref(),
                                    cx,
                                ))
                                .children(self.clipboard_prompt(cx))
                                .when(self.model.downloads.pending_removal_count() > 0, |pane| {
                                    pane.child(
                                        h_flex()
                                            .gap_2()
                                            .px_4()
                                            .child(format!(
                                                "Removed from list ({})",
                                                self.model.downloads.pending_removal_count()
                                            ))
                                            .child(
                                                super::components::button("undo-removal")
                                                    .ghost()
                                                    .label("Undo")
                                                    .on_click(cx.listener(|view, _, _, cx| {
                                                        view.model.downloads.undo_removals();
                                                        cx.notify();
                                                    })),
                                            ),
                                    )
                                })
                                .child(table::download_list(
                                    &self.model,
                                    &self.list_focus,
                                    &self.list_scroll,
                                    main_width,
                                    self.url_drag_over && cx.has_active_drag(),
                                    cx,
                                ))
                            }),
                    ),
            )
            .child(statusbar::status_bar(&self.model, client_width, cx))
            .when(!has_sidebar && self.drawer_open, |shell| {
                shell.child(
                    div()
                        .absolute()
                        .inset_0()
                        .when(draws_title_bar, |drawer| drawer.top(TITLE_BAR_HEIGHT))
                        .flex()
                        .child(
                            div()
                                .id("navigation-scrim")
                                .absolute()
                                .inset_0()
                                .bg(cx.theme().overlay)
                                .on_click(cx.listener(|this, _, window, cx| {
                                    this.toggle_drawer(window, cx)
                                })),
                        )
                        .child(
                            div()
                                .relative()
                                .child(sidebar::sidebar(self, true, window, cx)),
                        ),
                )
            })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::TestAppContext;
    use gpui_kit::test::TestWindowExt as _;

    #[gpui_kit::test]
    fn clipboard_review_prefills_add_without_opening_it_automatically(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        let executor = cx.executor();
        cx.write_to_clipboard(ClipboardItem::new_string("https://example.test/old".into()));
        view.update(cx, |view, cx| view.watch_clipboard(true, cx));
        cx.run_until_parked();
        executor.advance_clock(Duration::from_secs(1));
        assert!(view.read_with(cx, |view, _| view.clipboard_offer.is_none()));

        let url = "https://example.test/download.zip";
        cx.write_to_clipboard(ClipboardItem::new_string(url.into()));
        executor.advance_clock(Duration::from_secs(1));
        cx.update(|window, cx| window.draw(cx).clear(cx));
        assert!(!cx.update(|window, cx| window.has_active_dialog(cx)));
        cx.update(|window, cx| window.click("clipboard-review", cx));
        assert!(cx.update(|window, cx| window.has_active_dialog(cx)));
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.add.url.clone()),
            url
        );

        view.update(cx, |view, cx| view.watch_clipboard(false, cx));
        cx.write_to_clipboard(ClipboardItem::new_string("https://example.test/new".into()));
        executor.advance_clock(Duration::from_secs(1));
        assert!(view.read_with(cx, |view, _| view.clipboard_offer.is_none()));
    }
}
