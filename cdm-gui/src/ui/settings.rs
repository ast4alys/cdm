//! Settings dialog.
//!
//! Settings are owned by the daemon and mirrored here for editing. The dialog
//! is a GPUI Kit `Dialog` (opened through [`WindowExt`]) composed from `Form`,
//! `Input`, `Select`, `Switch`, and `GroupBox`; saving still round-trips the
//! existing config request/version protocol.

use crate::config::UiSettings;
use crate::model::UpdateStatus;
use gpui_kit::component::{
    ActiveTheme as _, IndexPath, WindowExt as _,
    button::{Button, ButtonVariants as _},
    dialog::DialogFooter,
    form::{Field, Form},
    group_box::{GroupBox, GroupBoxVariants as _},
    h_flex,
    input::{InputEvent, InputState},
    label::Label,
    select::{SearchableVec, Select, SelectEvent, SelectState},
    switch::Switch,
    v_flex,
};
use gpui_kit::{
    Context, Div, Entity, Render, Subscription, WeakEntity, Window, div, prelude::*, rems,
};

use super::RootView;
use super::bandwidth::{BandwidthControl, Scope};
use super::forms::{input_widget, new_input, normalize, sync_input};

/// Dialog width in rem so the dense settings form scales with the theme base
/// font; the value keeps labels and their controls on one line at the default
/// product base font.
const SETTINGS_DIALOG_WIDTH_REMS: f32 = 52.3;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SettingsField {
    Directory,
    ProxyUrl,
    ProxyUser,
    ProxyPassword,
    UserAgent,
    MaxConcurrent,
    RetryAttempts,
    RetryBase,
    RetryMax,
    MaxConnections,
    ConnectTimeout,
    TransferTimeout,
    UpdateInterval,
    UpdateBaseUrl,
    UpdatePinnedVersion,
}

impl SettingsField {
    fn capacity(self) -> usize {
        match self {
            Self::Directory => 1024,
            Self::ProxyUrl => 512,
            Self::ProxyUser => 128,
            Self::ProxyPassword => 256,
            Self::UserAgent => 256,
            Self::MaxConcurrent
            | Self::RetryAttempts
            | Self::RetryBase
            | Self::RetryMax
            | Self::MaxConnections
            | Self::ConnectTimeout
            | Self::TransferTimeout => 16,
            Self::UpdateInterval => 8,
            Self::UpdateBaseUrl => 511,
            Self::UpdatePinnedVersion => 63,
        }
    }

    fn numeric(self) -> bool {
        matches!(
            self,
            Self::MaxConcurrent
                | Self::RetryAttempts
                | Self::RetryBase
                | Self::RetryMax
                | Self::MaxConnections
                | Self::ConnectTimeout
                | Self::TransferTimeout
                | Self::UpdateInterval
        )
    }

    fn set(self, settings: &mut UiSettings, value: String) {
        match self {
            Self::Directory => settings.default_directory = value,
            Self::ProxyUrl => settings.proxy_url = value,
            Self::ProxyUser => settings.proxy_username = value,
            Self::ProxyPassword => settings.proxy_password = value,
            Self::UserAgent => settings.user_agent = value,
            Self::MaxConcurrent => settings.max_concurrent = value,
            Self::RetryAttempts => settings.retry_attempts = value,
            Self::RetryBase => settings.retry_base_delay = value,
            Self::RetryMax => settings.retry_max_delay = value,
            Self::MaxConnections => settings.max_connections = value,
            Self::ConnectTimeout => settings.connect_timeout = value,
            Self::TransferTimeout => settings.transfer_timeout = value,
            Self::UpdateInterval => settings.update_check_interval = value,
            Self::UpdateBaseUrl => settings.update_base_url = value,
            Self::UpdatePinnedVersion => settings.update_pinned_version = value,
        }
    }
}

impl RootView {
    pub(crate) fn open_settings(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.settings_open = true;
        self.settings_message = None;
        if self.live {
            if let Some(daemon) = self.daemon.as_mut() {
                match daemon.config_get() {
                    Ok(response) => match crate::config::parse_config_response(&response) {
                        Ok((version, settings)) => {
                            self.settings = settings;
                            self.config_version = version;
                        }
                        Err(error) => self.settings_message = Some(error),
                    },
                    Err(error) => {
                        self.settings_message = Some(format!("Could not load settings: {error}"));
                    }
                }
            } else {
                self.settings_message =
                    Some("The daemon is not connected; showing last loaded settings.".to_string());
            }
        }
        self.refresh_update_status();
        self.saved_theme = self.settings.theme.clone();
        self.apply_theme(cx);

        let settings = self.settings.clone();
        let width = rems(SETTINGS_DIALOG_WIDTH_REMS).to_pixels(window.rem_size());
        let root = cx.entity();
        let weak = root.downgrade();
        let view = cx.new(|cx| SettingsDialog::new(root, settings, window, cx));
        window.open_dialog(cx, move |dialog, _, _| {
            let weak = weak.clone();
            let weak_save = weak.clone();
            dialog
                .title("Settings")
                .w(width)
                .child(view.clone())
                .footer(
                    DialogFooter::new()
                        .child(
                            div()
                                .debug_selector(|| "settings-cancel".to_string())
                                .child(Button::new("settings-cancel").label("Cancel").on_click({
                                    let weak = weak.clone();
                                    move |_, window, cx| {
                                        if let Some(root) = weak.upgrade() {
                                            root.update(cx, |root, cx| root.close_settings(cx));
                                        }
                                        window.close_dialog(cx);
                                    }
                                })),
                        )
                        .child(
                            div().debug_selector(|| "settings-save".to_string()).child(
                                Button::new("settings-save")
                                    .label("Save settings")
                                    .primary()
                                    .on_click(move |_, window, cx| {
                                        if let Some(root) = weak_save.upgrade() {
                                            root.update(cx, |root, cx| {
                                                root.save_settings(window, cx)
                                            });
                                        }
                                    }),
                            ),
                        ),
                )
                .on_close(move |_, _, cx| {
                    if let Some(root) = weak.upgrade() {
                        root.update(cx, |root, cx| root.close_settings(cx));
                    }
                })
        });
        cx.notify();
    }

    pub(crate) fn close_settings(&mut self, cx: &mut Context<Self>) {
        self.settings_open = false;
        self.settings_message = None;
        // Theme is previewed live while the dialog is open; cancel restores
        // the value that was saved before the dialog loaded.
        self.settings.theme.clone_from(&self.saved_theme);
        self.apply_theme(cx);
        cx.notify();
    }

    pub(crate) fn save_settings(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let config = match self.settings.to_request_config() {
            Ok(config) => config,
            Err(error) => {
                self.settings_message = Some(error);
                cx.notify();
                return;
            }
        };

        let Some(daemon) = self.daemon.as_mut() else {
            self.settings_message = Some(
                "The daemon is not connected; settings were not saved. Try again when it reconnects."
                    .to_string(),
            );
            cx.notify();
            return;
        };
        let request = crate::config::config_request(self.config_version, config);
        match daemon.config_set(&request) {
            Ok(response) => match crate::config::parse_config_response(&response) {
                Ok((version, settings)) => {
                    self.config_version = version;
                    self.settings = settings;
                    self.saved_theme.clone_from(&self.settings.theme);
                    self.apply_theme(cx);
                    self.model.default_folder = self.settings.default_directory.clone();
                    // `draw_settings()` adopts the saved directory for the
                    // next Add and clears the explicit-folder flag.
                    let add = &mut self.model.downloads.dialogs.add;
                    add.folder = self.settings.default_directory.clone();
                    add.folder_explicit = false;
                    self.settings_open = false;
                    self.settings_message = None;
                    window.close_dialog(cx);
                }
                Err(error) => self.settings_message = Some(error),
            },
            Err(error) => {
                self.settings_message = Some(format!("Could not save settings: {error}"));
            }
        }
        cx.notify();
    }
}

// ---------------------------------------------------------------------------
// Dialog view
// ---------------------------------------------------------------------------

struct SettingsDialog {
    root: WeakEntity<RootView>,
    directory: Entity<InputState>,
    proxy_url: Entity<InputState>,
    proxy_user: Entity<InputState>,
    proxy_password: Entity<InputState>,
    user_agent: Entity<InputState>,
    max_concurrent: Entity<InputState>,
    retry_attempts: Entity<InputState>,
    retry_base: Entity<InputState>,
    retry_max: Entity<InputState>,
    max_speed: Entity<BandwidthControl>,
    max_connections: Entity<InputState>,
    connect_timeout: Entity<InputState>,
    transfer_timeout: Entity<InputState>,
    update_interval: Entity<InputState>,
    update_base_url: Entity<InputState>,
    update_pinned_version: Entity<InputState>,
    theme: Entity<SelectState<SearchableVec<String>>>,
    proxy_mode: Entity<SelectState<SearchableVec<String>>>,
    update_mode: Entity<SelectState<SearchableVec<String>>>,
    update_channel: Entity<SelectState<SearchableVec<String>>>,
    _subscriptions: Vec<Subscription>,
    _root_subscription: Subscription,
}

impl SettingsDialog {
    fn new(
        root: Entity<RootView>,
        settings: UiSettings,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Self {
        let mut subscriptions = Vec::new();

        let directory = new_input(
            window,
            cx,
            &settings.default_directory,
            "/home/user/Downloads",
        );
        let proxy_url = new_input(window, cx, &settings.proxy_url, "http://proxy.example:8080");
        let proxy_user = new_input(window, cx, &settings.proxy_username, "");
        let proxy_password = cx.new(|cx| {
            InputState::new(window, cx)
                .default_value(settings.proxy_password.clone())
                .masked(true)
        });
        let user_agent = new_input(window, cx, &settings.user_agent, "cdm/0.1");
        let max_concurrent = new_input(window, cx, &settings.max_concurrent, "3");
        let retry_attempts = new_input(window, cx, &settings.retry_attempts, "5");
        let retry_base = new_input(window, cx, &settings.retry_base_delay, "2");
        let retry_max = new_input(window, cx, &settings.retry_max_delay, "60");
        let max_speed = cx
            .new(|cx| BandwidthControl::new(&root, Scope::Global, &settings.max_speed, window, cx));
        let max_connections = new_input(window, cx, &settings.max_connections, "8");
        let connect_timeout = new_input(window, cx, &settings.connect_timeout, "10");
        let transfer_timeout = new_input(window, cx, &settings.transfer_timeout, "30");
        let update_interval = new_input(window, cx, &settings.update_check_interval, "24");
        let update_base_url = new_input(
            window,
            cx,
            &settings.update_base_url,
            "https://github.com/.../update-stable.json",
        );
        let update_pinned_version = new_input(window, cx, &settings.update_pinned_version, "0.4.0");

        bind_input(
            cx,
            window,
            &directory,
            SettingsField::Directory,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &proxy_url,
            SettingsField::ProxyUrl,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &proxy_user,
            SettingsField::ProxyUser,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &proxy_password,
            SettingsField::ProxyPassword,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &user_agent,
            SettingsField::UserAgent,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &max_concurrent,
            SettingsField::MaxConcurrent,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &retry_attempts,
            SettingsField::RetryAttempts,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &retry_base,
            SettingsField::RetryBase,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &retry_max,
            SettingsField::RetryMax,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &max_connections,
            SettingsField::MaxConnections,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &connect_timeout,
            SettingsField::ConnectTimeout,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &transfer_timeout,
            SettingsField::TransferTimeout,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &update_interval,
            SettingsField::UpdateInterval,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &update_base_url,
            SettingsField::UpdateBaseUrl,
            &mut subscriptions,
        );
        bind_input(
            cx,
            window,
            &update_pinned_version,
            SettingsField::UpdatePinnedVersion,
            &mut subscriptions,
        );

        let theme_labels = crate::config_schema::UI_THEME_CHOICES
            .iter()
            .map(|theme| theme_label(theme))
            .collect::<Vec<_>>();
        let theme_selected = crate::config_schema::UI_THEME_CHOICES
            .iter()
            .position(|theme| *theme == settings.theme)
            .unwrap_or(0);
        let theme = enum_select(window, cx, &theme_labels, theme_selected);

        let proxy_labels = [
            proxy_mode_label(0),
            proxy_mode_label(1),
            proxy_mode_label(2),
        ];
        let proxy_mode = enum_select(window, cx, &proxy_labels, settings.proxy_mode as usize);

        let update_mode_labels = crate::config_schema::UPDATE_MODE_CHOICES
            .iter()
            .map(|mode| update_mode_label(mode))
            .collect::<Vec<_>>();
        let update_mode_selected = crate::config_schema::UPDATE_MODE_CHOICES
            .iter()
            .position(|mode| *mode == settings.update_mode)
            .unwrap_or(0);
        let update_mode = enum_select(window, cx, &update_mode_labels, update_mode_selected);

        let update_channel_labels = crate::config_schema::UPDATE_CHANNEL_CHOICES
            .iter()
            .map(|channel| update_channel_label(channel))
            .collect::<Vec<_>>();
        let update_channel_selected = crate::config_schema::UPDATE_CHANNEL_CHOICES
            .iter()
            .position(|channel| *channel == settings.update_channel)
            .unwrap_or(0);
        let update_channel =
            enum_select(window, cx, &update_channel_labels, update_channel_selected);

        subscriptions.push(cx.subscribe(
            &theme,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if let SelectEvent::Confirm(Some(label)) = event {
                    this.set_theme(label, cx);
                }
            },
        ));
        subscriptions.push(cx.subscribe(
            &proxy_mode,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if let SelectEvent::Confirm(Some(label)) = event {
                    this.set_proxy_mode(label, cx);
                }
            },
        ));
        subscriptions.push(cx.subscribe(
            &update_mode,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if let SelectEvent::Confirm(Some(label)) = event {
                    this.set_update_mode(label, cx);
                }
            },
        ));
        subscriptions.push(cx.subscribe(
            &update_channel,
            |this, _, event: &SelectEvent<SearchableVec<String>>, cx| {
                if let SelectEvent::Confirm(Some(label)) = event {
                    this.set_update_channel(label, cx);
                }
            },
        ));

        let root_subscription = cx.observe(&root, |_, _, cx| cx.notify());

        Self {
            root: root.downgrade(),
            directory,
            proxy_url,
            proxy_user,
            proxy_password,
            user_agent,
            max_concurrent,
            retry_attempts,
            retry_base,
            retry_max,
            max_speed,
            max_connections,
            connect_timeout,
            transfer_timeout,
            update_interval,
            update_base_url,
            update_pinned_version,
            theme,
            proxy_mode,
            update_mode,
            update_channel,
            _subscriptions: subscriptions,
            _root_subscription: root_subscription,
        }
    }

    fn changed(
        &mut self,
        field: SettingsField,
        input: &Entity<InputState>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let value = input.read(cx).value().to_string();
        let value = normalize(field.numeric(), field.capacity(), &value);
        if value != input.read(cx).value() {
            input.update(cx, |state, cx| state.set_value(value.clone(), window, cx));
        }
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                field.set(&mut root.settings, value);
                cx.notify();
            });
        }
    }

    fn set_theme(&mut self, label: &str, cx: &mut Context<Self>) {
        let theme = match label {
            "Light" => "light",
            "Dark" => "dark",
            _ => "system",
        };
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                root.settings.theme = theme.to_string();
                root.apply_theme(cx);
                cx.notify();
            });
        }
    }

    fn set_proxy_mode(&mut self, label: &str, cx: &mut Context<Self>) {
        let mode = match label {
            "HTTP proxy" => 1,
            "SOCKS5 proxy" => 2,
            _ => 0,
        };
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                root.settings.proxy_mode = mode;
                cx.notify();
            });
        }
    }

    fn set_update_mode(&mut self, label: &str, cx: &mut Context<Self>) {
        let Some(value) = crate::config_schema::UPDATE_MODE_CHOICES
            .iter()
            .find(|mode| update_mode_label(mode) == label)
        else {
            return;
        };
        let value = (*value).to_string();
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                root.settings.update_mode = value;
                cx.notify();
            });
        }
    }

    fn set_update_channel(&mut self, label: &str, cx: &mut Context<Self>) {
        let Some(value) = crate::config_schema::UPDATE_CHANNEL_CHOICES
            .iter()
            .find(|channel| update_channel_label(channel) == label)
        else {
            return;
        };
        let value = (*value).to_string();
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                root.settings.update_channel = value;
                cx.notify();
            });
        }
    }

    fn toggle_clipboard(&mut self, checked: bool, cx: &mut Context<Self>) {
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| {
                root.settings.clipboard_monitor = checked;
                cx.notify();
            });
        }
    }

    fn browse_directory(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| root.pick_settings_directory(window, cx));
        }
    }

    fn check_now(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        if let Some(root) = self.root.upgrade() {
            root.update(cx, |root, cx| root.check_for_updates(true, window, cx));
        }
    }
}

fn bind_input(
    cx: &mut Context<SettingsDialog>,
    window: &mut Window,
    input: &Entity<InputState>,
    field: SettingsField,
    subscriptions: &mut Vec<Subscription>,
) {
    subscriptions.push(cx.subscribe_in(
        input,
        window,
        move |this, input, event: &InputEvent, window, cx| {
            if matches!(event, InputEvent::Change) {
                this.changed(field, input, window, cx);
            }
        },
    ));
}

fn enum_select<T>(
    window: &mut Window,
    cx: &mut Context<T>,
    labels: &[&'static str],
    selected: usize,
) -> Entity<SelectState<SearchableVec<String>>> {
    let items: Vec<String> = labels.iter().map(|label| label.to_string()).collect();
    cx.new(|cx| {
        SelectState::new(
            SearchableVec::new(items),
            Some(IndexPath::new(selected)),
            window,
            cx,
        )
    })
}

fn select_widget(
    id: &'static str,
    label: &'static str,
    state: &Entity<SelectState<SearchableVec<String>>>,
) -> Div {
    div().debug_selector(move || id.to_string()).w_full().child(
        Select::new(state)
            .id(id)
            .accessibility_label(label)
            .w_full(),
    )
}

fn field_description(field: Field, description: Option<&'static str>) -> Field {
    match description {
        Some(description) => field.description(description),
        None => field,
    }
}

fn switch_widget(id: &'static str, checked: bool, cx: &mut Context<SettingsDialog>) -> Div {
    let weak = cx.entity().downgrade();
    div()
        .debug_selector(move || id.to_string())
        .child(
            Switch::new(id)
                .checked(checked)
                .on_click(move |checked, _, cx| {
                    if let Some(dialog) = weak.upgrade() {
                        dialog.update(cx, |dialog, cx| dialog.toggle_clipboard(*checked, cx));
                    }
                }),
        )
}

impl Render for SettingsDialog {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let Some(root) = self.root.upgrade() else {
            return div().id("settings-fields").size_full();
        };
        let (settings, message, update) = root.read_with(cx, |root, _| {
            (
                root.settings.clone(),
                root.settings_message.clone(),
                root.model.update.clone(),
            )
        });

        sync_input(&self.directory, &settings.default_directory, window, cx);
        sync_input(&self.proxy_url, &settings.proxy_url, window, cx);
        sync_input(&self.proxy_user, &settings.proxy_username, window, cx);
        sync_input(&self.proxy_password, &settings.proxy_password, window, cx);
        sync_input(&self.user_agent, &settings.user_agent, window, cx);
        sync_input(&self.max_concurrent, &settings.max_concurrent, window, cx);
        sync_input(&self.retry_attempts, &settings.retry_attempts, window, cx);
        sync_input(&self.retry_base, &settings.retry_base_delay, window, cx);
        sync_input(&self.retry_max, &settings.retry_max_delay, window, cx);
        sync_input(&self.max_connections, &settings.max_connections, window, cx);
        sync_input(&self.connect_timeout, &settings.connect_timeout, window, cx);
        sync_input(
            &self.transfer_timeout,
            &settings.transfer_timeout,
            window,
            cx,
        );
        sync_input(
            &self.update_interval,
            &settings.update_check_interval,
            window,
            cx,
        );
        sync_input(&self.update_base_url, &settings.update_base_url, window, cx);
        sync_input(
            &self.update_pinned_version,
            &settings.update_pinned_version,
            window,
            cx,
        );

        let max_concurrent_label = crate::config::field_label("downloads.max_concurrent");
        let max_connections_label =
            crate::config::field_label("downloads.max_connections_per_download");
        let connect_timeout_label = crate::config::field_label("timeouts.connect_sec");
        let transfer_timeout_label = crate::config::field_label("timeouts.transfer_sec");
        let user_agent_label = crate::config::field_label("downloads.user_agent");
        let retry_attempts_label = crate::config::field_label("retry.max_attempts");
        let retry_base_label = crate::config::field_label("retry.base_delay_sec");
        let retry_max_label = crate::config::field_label("retry.max_delay_sec");
        let new_download_hint = crate::config::apply_hint("downloads.max_connections_per_download");
        let directory_hint = crate::config::apply_hint("downloads.default_directory");

        let general =
            GroupBox::new()
                .id("settings-general")
                .title("General")
                .outline()
                .child(
                    Form::vertical()
                        .child(
                            Field::new()
                                .label("Theme")
                                .description("System follows the desktop light or dark preference.")
                                .child(select_widget("settings-theme", "Theme", &self.theme)),
                        )
                        .child(Field::new().label("Monitor clipboard for URLs").child(
                            switch_widget("settings-clipboard", settings.clipboard_monitor, cx),
                        ))
                        .child(
                            Field::new()
                                .label(crate::config::field_label("downloads.default_directory"))
                                .description(directory_hint.unwrap_or_default())
                                .child(
                                    h_flex()
                                        .gap_2()
                                        .w_full()
                                        .child(div().flex_1().min_w_0().child(input_widget(
                                            "settings-directory",
                                            &self.directory,
                                        )))
                                        .child(
                                            div()
                                                .debug_selector(|| "settings-browse".to_string())
                                                .child(
                                                    Button::new("settings-browse")
                                                        .label("Browse")
                                                        .on_click(cx.listener(
                                                            |this, _, window, cx| {
                                                                this.browse_directory(window, cx);
                                                            },
                                                        )),
                                                ),
                                        ),
                                ),
                        )
                        .child(Field::new().label(max_concurrent_label).child(input_widget(
                            "settings-max-concurrent",
                            &self.max_concurrent,
                        ))),
                );

        let updates = GroupBox::new()
            .id("settings-updates")
            .title("Updates")
            .outline()
            .child(
                Form::vertical()
                    .child(Field::new().label("Mode").child(select_widget(
                        "settings-update-mode",
                        "Update mode",
                        &self.update_mode,
                    )))
                    .child(Field::new().label("Channel").child(select_widget(
                        "settings-update-channel",
                        "Update channel",
                        &self.update_channel,
                    )))
                    .child(
                        Field::new()
                            .label(crate::config::field_label("update.check_interval_hours"))
                            .child(input_widget(
                                "settings-update-interval",
                                &self.update_interval,
                            )),
                    )
                    .child(
                        Field::new()
                            .label(crate::config::field_label("update.base_url"))
                            .child(input_widget(
                                "settings-update-base-url",
                                &self.update_base_url,
                            )),
                    )
                    .child(
                        Field::new()
                            .label(crate::config::field_label("update.pinned_version"))
                            .child(input_widget(
                                "settings-update-pinned",
                                &self.update_pinned_version,
                            )),
                    )
                    .child(
                        Field::new()
                            .label("Update status")
                            .description(update_summary(update.as_ref()))
                            .child(
                                div()
                                    .debug_selector(|| "settings-update-check".to_string())
                                    .child(
                                        Button::new("settings-update-check")
                                            .label("Check now")
                                            .on_click(cx.listener(|this, _, window, cx| {
                                                this.check_now(window, cx);
                                            })),
                                    ),
                            ),
                    ),
            );

        let connections = GroupBox::new()
            .id("settings-connections")
            .title("Connections")
            .outline()
            .child(
                Form::vertical()
                    .child(
                        field_description(
                            Field::new().label(max_connections_label),
                            new_download_hint,
                        )
                        .child(input_widget(
                            "settings-max-connections",
                            &self.max_connections,
                        )),
                    )
                    .child(
                        Field::new()
                            .label(connect_timeout_label)
                            .child(input_widget(
                                "settings-connect-timeout",
                                &self.connect_timeout,
                            )),
                    )
                    .child(
                        Field::new()
                            .label(transfer_timeout_label)
                            .child(input_widget(
                                "settings-transfer-timeout",
                                &self.transfer_timeout,
                            )),
                    )
                    .child(
                        Field::new()
                            .label(user_agent_label)
                            .child(input_widget("settings-user-agent", &self.user_agent)),
                    ),
            );

        let retries = GroupBox::new()
            .id("settings-retries")
            .title("Retries")
            .outline()
            .child(
                Form::vertical()
                    .child(Field::new().label(retry_attempts_label).child(input_widget(
                        "settings-retry-attempts",
                        &self.retry_attempts,
                    )))
                    .child(
                        Field::new()
                            .label(retry_base_label)
                            .child(input_widget("settings-retry-base", &self.retry_base)),
                    )
                    .child(
                        Field::new()
                            .label(retry_max_label)
                            .child(input_widget("settings-retry-max", &self.retry_max)),
                    ),
            );

        let bandwidth = GroupBox::new()
            .id("settings-bandwidth")
            .title("Bandwidth")
            .outline()
            .child(self.max_speed.clone());

        let proxy = GroupBox::new()
            .id("settings-proxy")
            .title("Proxy")
            .outline()
            .child(
                Form::vertical()
                    .child(Field::new().label("Mode").child(select_widget(
                        "settings-proxy-mode",
                        "Proxy mode",
                        &self.proxy_mode,
                    )))
                    .child(
                        Field::new()
                            .label("Proxy URL")
                            .child(input_widget("settings-proxy-url", &self.proxy_url)),
                    )
                    .child(
                        Field::new()
                            .label("Username")
                            .child(input_widget("settings-proxy-user", &self.proxy_user)),
                    )
                    .child(
                        Field::new()
                            .label("Password")
                            .description(if settings.has_stored_password {
                                "A password is stored. Leave this field empty to keep it."
                            } else {
                                "Stored by the daemon; only sent when you type a new value."
                            })
                            .child(input_widget(
                                "settings-proxy-password",
                                &self.proxy_password,
                            )),
                    ),
            );

        let message =
            message.map(|message| Label::new(message).text_sm().text_color(cx.theme().warning));

        div()
            .id("settings-fields")
            .p_4()
            .child(
                v_flex()
                    .gap_4()
                    .when_some(message, |this, message| this.child(message))
                    .child(general)
                    .child(updates)
                    .child(connections)
                    .child(retries)
                    .child(bandwidth)
                    .child(proxy)
                    .child(
                        Label::new(
                            "Saving asks the daemon to validate, write config.toml atomically, and apply it.",
                        )
                        .text_sm()
                        .text_color(cx.theme().muted_foreground),
                    ),
            )
    }
}

fn theme_label(theme: &str) -> &'static str {
    match theme {
        "light" => "Light",
        "dark" => "Dark",
        _ => "System",
    }
}

fn proxy_mode_label(mode: u8) -> &'static str {
    match mode {
        1 => "HTTP proxy",
        2 => "SOCKS5 proxy",
        _ => "No proxy",
    }
}

fn update_mode_label(mode: &str) -> &'static str {
    match mode {
        "download" => "Download in background",
        "auto" => "Install automatically",
        "off" => "Off",
        _ => "Notify only",
    }
}

fn update_channel_label(channel: &str) -> &'static str {
    match channel {
        "rc" => "Release candidates",
        _ => "Stable",
    }
}

fn update_summary(update: Option<&UpdateStatus>) -> String {
    match update {
        Some(status) => format!(
            "Last check: {} — {} {}",
            crate::model::format_epoch_utc(status.last_check),
            status.banner_text(),
            status.guidance()
        ),
        None => "No update status from the daemon yet.".to_string(),
    }
}

#[cfg(test)]
mod tests {
    use gpui_kit::component::WindowExt as _;
    use gpui_kit::test::TestWindowExt as _;
    use gpui_kit::{ClipboardItem, Modifiers, TestAppContext};

    fn draw(cx: &mut gpui_kit::VisualTestContext) {
        cx.update(|window, cx| window.render_frame(cx));
    }

    fn open(
        cx: &mut TestAppContext,
    ) -> (
        gpui_kit::Entity<super::RootView>,
        &mut gpui_kit::VisualTestContext,
    ) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        let settings = cx.update(|window, _| {
            window
                .within("sidebar")
                .find_by_label("Settings")
                .bounds()
                .center()
        });
        cx.simulate_click(settings, Modifiers::none());
        draw(cx);
        (view, cx)
    }

    /// Open a Select with the pointer, move its cursor with the keyboard, and
    /// commit with Enter. This is also the keyboard-only path users get.
    fn choose_next(cx: &mut gpui_kit::VisualTestContext, trigger: &'static str, steps: usize) {
        let trigger = cx
            .debug_bounds(trigger)
            .unwrap_or_else(|| panic!("{trigger} is not rendered"))
            .center();
        cx.simulate_click(trigger, Modifiers::none());
        draw(cx);
        for _ in 0..steps {
            cx.update(|window, cx| window.press("down", cx));
        }
        cx.update(|window, cx| window.press("enter", cx));
        draw(cx);
    }

    #[gpui_kit::test]
    fn settings_bandwidth_control_sends_integer_byte_rates(cx: &mut TestAppContext) {
        use gpui_kit::{ScrollDelta, px};

        let (view, cx) = open(cx);
        cx.update(|window, cx| {
            window.scroll(
                "settings-max-concurrent",
                ScrollDelta::Pixels(gpui_kit::point(px(0.), px(-1100.))),
                cx,
            );
        });
        draw(cx);
        cx.update(|window, cx| window.click("bandwidth-toggle", cx));
        draw(cx);
        let request = |view: &super::RootView, _: &gpui_kit::App| {
            view.settings.to_request_config().unwrap()["throttle"]["max_speed_bytes_per_sec"]
                .as_u64()
        };
        assert_eq!(view.read_with(cx, request), Some(5 * 1024 * 1024));

        let amount = cx.debug_bounds("bandwidth-amount").unwrap().center();
        cx.simulate_click(amount, Modifiers::none());
        cx.simulate_keystrokes("ctrl-a");
        cx.simulate_input("512");
        draw(cx);
        cx.update(|window, cx| window.click("bandwidth-unit", cx));
        draw(cx);
        cx.update(|window, cx| {
            window.press("up", cx);
            window.press("enter", cx);
        });
        draw(cx);
        assert_eq!(view.read_with(cx, request), Some(512 * 1024));
    }

    #[gpui_kit::test]
    fn settings_fields_accept_typing_and_paste(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);

        assert!(cx.debug_bounds("settings-max-concurrent").is_some());
        assert!(cx.debug_bounds("settings-proxy-user").is_some());
        assert!(cx.debug_bounds("settings-proxy-password").is_some());
        assert!(cx.debug_bounds("settings-browse").is_some());

        let field = cx
            .debug_bounds("settings-max-concurrent")
            .expect("numeric field is rendered");
        cx.simulate_click(field.center(), Modifiers::none());
        cx.write_to_clipboard(ClipboardItem::new_string("12".to_string()));
        cx.simulate_keystrokes("ctrl-v");

        assert_eq!(
            view.read_with(cx, |view, _| view.settings.max_concurrent.clone()),
            "312"
        );
    }

    #[gpui_kit::test]
    fn close_button_dismisses_settings(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);
        cx.update(|window, cx| window.click("close", cx));
        draw(cx);
        assert!(!view.read_with(cx, |view, _| view.settings_open));
    }

    #[gpui_kit::test]
    fn clipboard_toggle_flips_the_saved_value(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);

        let toggle = cx
            .debug_bounds("settings-clipboard")
            .expect("clipboard toggle is rendered");
        let before = view.read_with(cx, |view, _| view.settings.clipboard_monitor);
        cx.simulate_click(toggle.center(), Modifiers::none());
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.clipboard_monitor),
            !before
        );
    }

    #[gpui_kit::test]
    fn theme_select_previews_and_cancel_restores(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);

        assert_eq!(
            view.read_with(cx, |view, _| view.settings.theme.clone()),
            "system"
        );
        choose_next(cx, "settings-theme", 1);
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.theme.clone()),
            "light"
        );
        choose_next(cx, "settings-theme", 1);
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.theme.clone()),
            "dark"
        );
        assert_eq!(
            cx.update(|_, cx| gpui_kit::component::Theme::global(cx).mode),
            gpui_kit::component::ThemeMode::Dark,
            "the live preview installs the product dark palette"
        );

        draw(cx);
        cx.update(|window, cx| window.click("settings-cancel", cx));
        let (open, theme) = view.read_with(cx, |view, _| {
            (view.settings_open, view.settings.theme.clone())
        });
        assert!(!open);
        assert_eq!(theme, "system");
        assert_eq!(
            cx.update(|_, cx| gpui_kit::component::Theme::global(cx).mode),
            gpui_kit::component::ThemeMode::Light,
            "cancel restores the saved system theme"
        );
    }

    #[gpui_kit::test]
    fn updates_section_exposes_mode_channel_and_manual_check(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);

        assert!(cx.debug_bounds("settings-update-mode").is_some());
        assert!(cx.debug_bounds("settings-update-channel").is_some());
        assert!(cx.debug_bounds("settings-update-interval").is_some());
        assert!(cx.debug_bounds("settings-update-check").is_some());

        let before = view.read_with(cx, |view, _| view.settings.update_mode.clone());
        choose_next(cx, "settings-update-mode", 1);
        let after = view.read_with(cx, |view, _| view.settings.update_mode.clone());
        assert_ne!(before, after);

        // With no daemon the manual check reports inline and through a
        // transient error notification.
        let check = cx
            .debug_bounds("settings-update-check")
            .expect("check button is rendered");
        cx.simulate_click(check.center(), Modifiers::none());
        draw(cx);
        assert!(view.read_with(cx, |view, _| view.settings_message.is_some()));
        assert_eq!(
            cx.update(|window, cx| window.notifications(cx).len()),
            1,
            "a failed update check should notify"
        );
    }
}
