//! Workspace settings with a discardable draft and live theme preview.

use super::components::{ButtonLabel as _, ChoiceChanged, ChoiceSelect};
use crate::config::UiSettings;
use gpui_kit::component::{
    ActiveTheme as _, Disableable as _, WindowExt as _,
    button::ButtonVariants as _,
    dialog::DialogFooter,
    input::{InputEvent, InputState},
    switch::Switch,
};
use gpui_kit::{
    Context, Div, Entity, Render, Subscription, WeakEntity, Window, div, prelude::*, px,
};

use super::RootView;
use super::bandwidth::{BandwidthControl, Scope};
use super::forms::{input_widget, new_input, normalize, sync_input};

use super::{components, tokens::*};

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
        if self.settings_open {
            return;
        }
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
        self.apply_theme(cx);

        let settings = self.settings.clone();
        self.settings_original = Some(settings.clone());
        let root = cx.entity();
        let view = cx.new(|cx| SettingsDialog::new(root, settings, window, cx));
        self.settings_view = Some(view);
        cx.notify();
    }

    pub(super) fn settings_can_save(&self) -> bool {
        self.settings_original
            .as_ref()
            .is_some_and(|original| original != &self.settings)
            && self.settings.validate_draft().is_ok()
    }

    pub(crate) fn close_settings(&mut self, cx: &mut Context<Self>) {
        self.settings_open = false;
        self.settings_view = None;
        self.settings_message = None;
        if let Some(original) = self.settings_original.take() {
            self.settings = original;
        }
        self.apply_theme(cx);
        cx.notify();
    }

    pub(super) fn cancel_settings(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.close_settings(cx);
        self.list_focus.focus(window, cx);
    }

    pub(super) fn leave_settings(
        &mut self,
        status: crate::model::StatusFilter,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if self
            .settings_original
            .as_ref()
            .is_none_or(|original| original == &self.settings)
        {
            self.cancel_settings(window, cx);
            if self.model.downloads.filter.status() != status {
                self.set_status_filter(status, cx);
            }
            return;
        }
        let weak = cx.entity().downgrade();
        window.open_dialog(cx, move |dialog, _, cx| {
            let save = weak.clone();
            let discard = weak.clone();
            let valid = weak
                .read_with(cx, |root, _| root.settings_can_save())
                .unwrap_or(false);
            dialog
                .centered()
                .w(px(FORM_WIDTH))
                .title("Save settings changes?")
                .child("Save your changes before returning to downloads.")
                .footer(
                    DialogFooter::new()
                        .child(
                            components::button("keep-editing")
                                .outline()
                                .caption("Keep editing")
                                .on_click(|_, window, cx| window.close_dialog(cx)),
                        )
                        .child(
                            components::button("discard-settings")
                                .outline()
                                .caption("Discard")
                                .on_click(move |_, window, cx| {
                                    window.close_dialog(cx);
                                    if let Some(root) = discard.upgrade() {
                                        root.update(cx, |root, cx| {
                                            root.cancel_settings(window, cx);
                                            if root.model.downloads.filter.status() != status {
                                                root.set_status_filter(status, cx);
                                            }
                                        });
                                    }
                                }),
                        )
                        .child(
                            components::button("save-and-leave")
                                .primary()
                                .caption("Save")
                                .disabled(!valid)
                                .on_click(move |_, window, cx| {
                                    window.close_dialog(cx);
                                    if let Some(root) = save.upgrade() {
                                        root.update(cx, |root, cx| {
                                            root.save_settings(window, cx);
                                            if !root.settings_open {
                                                root.set_status_filter(status, cx);
                                            }
                                        });
                                    }
                                }),
                        ),
                )
        });
    }
}

// ---------------------------------------------------------------------------
// Dialog view
// ---------------------------------------------------------------------------

pub(super) struct SettingsDialog {
    update_advanced: bool,
    extra_open: bool,
    browse_focus: gpui_kit::FocusHandle,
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
    theme: Entity<ChoiceSelect>,
    proxy_mode: Entity<ChoiceSelect>,
    update_mode: Entity<ChoiceSelect>,
    update_channel: Entity<ChoiceSelect>,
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
        let theme = cx.new(|cx| {
            ChoiceSelect::new(
                "settings-theme",
                "Theme",
                theme_labels,
                theme_selected,
                window,
                cx,
            )
        });

        let proxy_labels = [
            proxy_mode_label(0),
            proxy_mode_label(1),
            proxy_mode_label(2),
        ];
        let proxy_mode = cx.new(|cx| {
            ChoiceSelect::new(
                "settings-proxy-mode",
                "Proxy mode",
                proxy_labels.to_vec(),
                settings.proxy_mode as usize,
                window,
                cx,
            )
        });

        let update_mode_labels = crate::config_schema::UPDATE_MODE_CHOICES
            .iter()
            .map(|mode| update_mode_label(mode))
            .collect::<Vec<_>>();
        let update_mode_selected = crate::config_schema::UPDATE_MODE_CHOICES
            .iter()
            .position(|mode| *mode == settings.update_mode)
            .unwrap_or(0);
        let update_mode = cx.new(|cx| {
            ChoiceSelect::new(
                "settings-update-mode",
                "Update mode",
                update_mode_labels,
                update_mode_selected,
                window,
                cx,
            )
        });

        let update_channel_labels = crate::config_schema::UPDATE_CHANNEL_CHOICES
            .iter()
            .map(|channel| update_channel_label(channel))
            .collect::<Vec<_>>();
        let update_channel_selected = crate::config_schema::UPDATE_CHANNEL_CHOICES
            .iter()
            .position(|channel| *channel == settings.update_channel)
            .unwrap_or(0);
        let update_channel = cx.new(|cx| {
            ChoiceSelect::new(
                "settings-update-channel",
                "Release channel",
                update_channel_labels,
                update_channel_selected,
                window,
                cx,
            )
        });

        subscriptions.push(cx.subscribe(&theme, |this, _, event: &ChoiceChanged, cx| {
            this.set_theme(event.0, cx)
        }));
        subscriptions.push(
            cx.subscribe(&proxy_mode, |this, _, event: &ChoiceChanged, cx| {
                this.set_proxy_mode(event.0, cx)
            }),
        );
        subscriptions.push(
            cx.subscribe(&update_mode, |this, _, event: &ChoiceChanged, cx| {
                this.set_update_mode(event.0, cx)
            }),
        );
        subscriptions.push(
            cx.subscribe(&update_channel, |this, _, event: &ChoiceChanged, cx| {
                this.set_update_channel(event.0, cx)
            }),
        );

        let root_subscription = cx.observe(&root, |_, _, cx| cx.notify());

        Self {
            update_advanced: false,
            extra_open: false,
            browse_focus: cx.focus_handle(),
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
            root.update(cx, |root, cx| {
                root.pick_settings_directory(self.browse_focus.clone(), window, cx)
            });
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

fn section(title: &'static str) -> Div {
    div()
        .flex()
        .flex_col()
        .gap(px(GAP))
        .child(Text::Section.style(div()).child(title))
}

fn settings_row(label: &str, control: gpui_kit::AnyElement, wide: bool) -> Div {
    div()
        .flex()
        .w_full()
        .when(wide, |row| row.gap(px(REGION)).items_start())
        .when(!wide, |row| row.flex_col().gap(px(LABEL_GAP)))
        .child(
            Text::Body
                .style(div())
                .when(wide, |label| {
                    label
                        .w(px(SETTINGS_LABEL))
                        .flex_shrink_0()
                        .pt(px(LABEL_GAP))
                })
                .child(label.to_owned()),
        )
        .child(div().min_w_0().flex_1().child(control))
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

        let client_width = f32::from(window.viewport_size().width);
        let drawer = client_width < DRAWER_AT;
        let trigger = root.read(cx).drawer_trigger.clone();
        let main_width = client_width
            - if client_width >= DRAWER_AT {
                SIDEBAR
            } else {
                0.
            };
        let side_by_side = main_width.min(SETTINGS_WIDTH) - 2. * FORM_INSET >= SETTINGS_COLUMNS_AT;
        let row =
            |label: &str, control: gpui_kit::AnyElement| settings_row(label, control, side_by_side);
        let directory_label = crate::config::field_label("downloads.default_directory");
        let new_downloads = crate::config::apply_hint("downloads.max_connections_per_download")
            .unwrap_or("Applies to new downloads");
        let number = |id, state| {
            input_widget(id, state)
                .max_w(px(SETTINGS_NUMBER))
                .into_any_element()
        };
        let muted = cx.theme().muted_foreground;
        let can_save = root.read_with(cx, |root, _| root.settings_can_save());
        let appearance =
            section("Appearance").child(row("Theme", self.theme.clone().into_any_element()));
        let downloads =
            section("Downloads")
                .child(row(
                    "Monitor clipboard for URLs",
                    switch_widget("settings-clipboard", settings.clipboard_monitor, cx)
                        .into_any_element(),
                ))
                .child(row(
                    &directory_label,
                    super::forms::destination_controls(
                        input_widget("settings-directory", &self.directory),
                        div().debug_selector(|| "settings-browse".into()).child(
                            components::button("settings-browse")
                                .outline()
                                .caption("Browse")
                                .track_focus(&self.browse_focus)
                                .on_click(cx.listener(|this, _, window, cx| {
                                    this.browse_directory(window, cx)
                                })),
                        ),
                        main_width < STACK_BROWSE_AT,
                    )
                    .into_any_element(),
                ))
                .child(row(
                    "Concurrent downloads",
                    number("settings-max-concurrent", &self.max_concurrent),
                ));
        let connections = section("Connections").child(row(
            "Connections per download",
            div()
                .flex()
                .flex_col()
                .gap(px(LABEL_GAP))
                .child(number("settings-max-connections", &self.max_connections))
                .child(
                    Text::Help
                        .style(div())
                        .text_color(muted)
                        .child(new_downloads),
                )
                .into_any_element(),
        ));
        let updates = section("Updates")
            .child(row(
                "Update mode",
                self.update_mode.clone().into_any_element(),
            ))
            .child(row(
                "Release channel",
                self.update_channel.clone().into_any_element(),
            ))
            .child(row(
                "Check interval",
                div()
                    .flex()
                    .items_center()
                    .gap(px(REGION))
                    .child(number("settings-update-interval", &self.update_interval))
                    .child("hours")
                    .into_any_element(),
            ))
            .child(row(
                "Last checked",
                div()
                    .flex()
                    .items_center()
                    .gap(px(REGION))
                    .flex_wrap()
                    .child(Text::Help.style(div()).text_color(muted).child(
                        update.as_ref().map_or_else(
                            || "Never".to_owned(),
                            |update| crate::model::format_epoch_utc(update.last_check),
                        ),
                    ))
                    .child(
                        div()
                            .debug_selector(|| "settings-update-check".into())
                            .child(
                                components::button("settings-update-check")
                                    .outline()
                                    .caption("Check now")
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.check_now(window, cx)
                                    })),
                            ),
                    )
                    .into_any_element(),
            ))
            .child(
                components::disclosure("update-advanced", "Advanced", self.update_advanced)
                    .on_click(cx.listener(|this, _, _, cx| {
                        this.update_advanced = !this.update_advanced;
                        cx.notify();
                    })),
            )
            .when(self.update_advanced, |section| {
                section
                    .child(row(
                        "Manifest URL",
                        input_widget("settings-update-base-url", &self.update_base_url)
                            .into_any_element(),
                    ))
                    .child(row(
                        "Pinned version",
                        input_widget("settings-update-pinned", &self.update_pinned_version)
                            .into_any_element(),
                    ))
            });
        let notes = update
            .as_ref()
            .map(|update| update.notes_url.clone())
            .filter(|url| crate::model::is_http_url(url))
            .unwrap_or_else(|| {
                format!(
                    "https://github.com/ast4alys/cdm/releases/tag/v{}",
                    env!("CDM_VERSION")
                )
            });
        let about = section("About")
            .child(row(
                "Installed version",
                Text::Metric
                    .style(div())
                    .child(env!("CDM_VERSION"))
                    .into_any_element(),
            ))
            .child(row(
                "Release channel",
                div()
                    .child(update_channel_label(&settings.update_channel))
                    .into_any_element(),
            ))
            .child(row(
                "Release notes",
                gpui_kit::component::link::Link::new("release-notes")
                    .href(notes)
                    .child("View release notes")
                    .into_any_element(),
            ));
        let cancel = self.root.clone();
        let save = self.root.clone();

        div().id("settings-fields").size_full().flex().flex_col().min_h_0().bg(cx.theme().table)
            .child(div().flex().items_center().h(px(TOOLBAR)).px(px(FORM_INSET)).gap(px(GAP)).flex_shrink_0()
                .when(drawer, |header| {
                    let root = self.root.clone();
                    header.child(components::icon_target("navigation", gpui_kit::assets::IconName::Menu, "Navigation", false)
                        .track_focus(&trigger)
                        .on_click(move |_, window, cx| {
                            if let Some(root) = root.upgrade() {
                                root.update(cx, |root, cx| root.toggle_drawer(window, cx));
                            }
                        }))
                })
                .child(Text::Title.style(div()).child("Settings")))
            .child(div().id("settings-scroll").debug_selector(|| "settings-scroll".into()).flex_1().min_h_0().overflow_y_scroll().child(
                div().w_full().max_w(px(SETTINGS_WIDTH)).px(px(FORM_INSET)).py(px(FORM_INSET))
                    .flex().flex_col().gap(px(SECTION))
                    .child(appearance).child(downloads).child(connections).child(updates).child(about)
                    .child(components::disclosure("settings-extra", "More settings", self.extra_open)
                        .on_click(cx.listener(|this, _, _, cx| {
                            this.extra_open = !this.extra_open;
                            cx.notify();
                        })))
                    .when(self.extra_open, |body| body
                        .child(section("Connection options")
                            .child(row("Connect timeout", number("settings-connect-timeout", &self.connect_timeout)))
                            .child(row("Transfer timeout", number("settings-transfer-timeout", &self.transfer_timeout)))
                            .child(row("User agent", input_widget("settings-user-agent", &self.user_agent).into_any_element())))
                        .child(section("Retries")
                            .child(row("Maximum attempts", number("settings-retry-attempts", &self.retry_attempts)))
                            .child(row("Base delay", number("settings-retry-base", &self.retry_base)))
                            .child(row("Maximum delay", number("settings-retry-max", &self.retry_max))))
                        .child(section("Bandwidth").child(self.max_speed.clone()))
                        .child(section("Proxy")
                            .child(row("Proxy mode", self.proxy_mode.clone().into_any_element()))
                            .child(row("Proxy URL", input_widget("settings-proxy-url", &self.proxy_url).into_any_element()))
                            .child(row("Username", input_widget("settings-proxy-user", &self.proxy_user).into_any_element()))
                            .child(row("Password", input_widget("settings-proxy-password", &self.proxy_password).into_any_element()))
                            .when(settings.has_stored_password, |proxy| proxy.child(Text::Help.style(div())
                                .text_color(muted).child("Leave the password empty to keep the stored value.")))))
            ))
            .child(div().flex().items_center().justify_end().gap(px(GAP)).px(px(FORM_INSET))
                .h(px(TOOLBAR)).flex_shrink_0().bg(cx.theme().background)
                .when_some(message.or_else(|| root.read(cx).settings.validate_draft().err()), |footer, message| {
                    let tooltip = message.clone();
                    footer.child(Text::Help.style(div()).id("settings-message").min_w_0()
                        .flex_1().truncate().text_color(cx.theme().warning)
                        .tooltip(move |window, cx| gpui_kit::component::tooltip::Tooltip::new(tooltip.clone()).build(window, cx))
                        .child(message))
                })
                .child(div().id("settings-cancel-slot").debug_selector(|| "settings-cancel".into()).child(
                    components::button("settings-cancel").outline().caption("Cancel")
                        .on_click(move |_, window, cx| {
                            if let Some(root) = cancel.upgrade() {
                                root.update(cx, |root, cx| root.cancel_settings(window, cx));
                            }
                        })
                ))
                .child(div().debug_selector(|| "settings-save".into()).child(
                    components::button("settings-save").primary().caption("Save changes").disabled(!can_save)
                        .on_click(move |_, window, cx| {
                            if let Some(root) = save.upgrade() {
                                root.update(cx, |root, cx| root.save_settings(window, cx));
                            }
                        })
                )))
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

    fn open_with_client_decorations(
        cx: &mut TestAppContext,
    ) -> (
        gpui_kit::Entity<super::RootView>,
        &mut gpui_kit::VisualTestContext,
    ) {
        let (view, cx) = open(cx);
        cx.simulate_window_decorations_change(
            cx.windows()[0],
            gpui_kit::Decorations::Client {
                tiling: gpui_kit::Tiling::default(),
            },
        );
        draw(cx);
        (view, cx)
    }

    fn scroll_to_setting(cx: &mut gpui_kit::VisualTestContext, id: &'static str) {
        use gpui_kit::{ScrollDelta, point, px};

        let viewport = cx.debug_bounds("settings-scroll").unwrap().center();
        let field = cx.update(|window, _| window.find(id).bounds().center());
        cx.simulate_event(gpui_kit::ScrollEvent {
            position: viewport,
            delta: ScrollDelta::Pixels(point(px(0.), viewport.y - field.y)),
            ..Default::default()
        });
        draw(cx);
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
    fn settings_disclosures_align_with_the_form_grid(cx: &mut TestAppContext) {
        use super::{REGION, SETTINGS_LABEL};
        use gpui_kit::px;

        let (_, cx) = open_with_client_decorations(cx);
        let editor_x = cx.debug_bounds("settings-update-interval").unwrap().left();
        let label_x = editor_x - px(SETTINGS_LABEL + REGION);

        for (trigger, fields) in [
            (
                "update-advanced",
                ["settings-update-base-url", "settings-update-pinned"],
            ),
            (
                "settings-extra",
                ["settings-connect-timeout", "settings-transfer-timeout"],
            ),
        ] {
            scroll_to_setting(cx, trigger);
            cx.update(|window, cx| {
                let bounds = window.find(trigger).bounds();
                assert_eq!(bounds.left(), label_x, "{trigger} aligns with labels");
                assert!(bounds.right() < editor_x, "{trigger} hugs its contents");
                window.click(trigger, cx);
            });
            draw(cx);
            for field in fields {
                let bounds = cx.debug_bounds(field).expect("expanded field is rendered");
                assert_eq!(bounds.left(), editor_x, "{field} aligns with editors");
            }
        }
    }

    #[gpui_kit::test]
    fn settings_bandwidth_control_sends_integer_byte_rates(cx: &mut TestAppContext) {
        let (view, cx) = open_with_client_decorations(cx);
        scroll_to_setting(cx, "settings-extra");
        cx.update(|window, cx| window.click("settings-extra", cx));
        draw(cx);
        scroll_to_setting(cx, "bandwidth-toggle");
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
    fn cancel_button_dismisses_settings(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);
        cx.update(|window, cx| window.click("settings-cancel", cx));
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
    fn pending_edits_offer_keep_editing_and_discard_on_navigation(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);
        let original = view.read_with(cx, |view, _| view.settings.clipboard_monitor);
        let toggle = cx.debug_bounds("settings-clipboard").unwrap().center();
        cx.simulate_click(toggle, Modifiers::none());
        draw(cx);
        cx.update(|window, cx| window.click("Completed", cx));
        draw(cx);
        cx.update(|window, cx| window.click("keep-editing", cx));
        draw(cx);
        assert!(view.read_with(cx, |view, _| view.settings_open));
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.clipboard_monitor),
            !original
        );
        cx.update(|window, cx| window.click("Completed", cx));
        draw(cx);
        cx.update(|window, cx| window.click("discard-settings", cx));
        draw(cx);
        view.read_with(cx, |view, _| {
            assert!(!view.settings_open);
            assert_eq!(view.settings.clipboard_monitor, original);
            assert_eq!(
                view.model.downloads.filter.status(),
                crate::model::StatusFilter::Completed
            );
        });
    }

    #[gpui_kit::test]
    fn settings_selects_use_control_geometry(cx: &mut TestAppContext) {
        let (_, cx) = open(cx);

        for id in [
            "settings-theme",
            "settings-update-mode",
            "settings-update-channel",
        ] {
            let bounds = cx.debug_bounds(id).expect(id);
            assert_eq!(
                bounds.size,
                gpui_kit::size(super::px(224.), super::px(32.)),
                "{id}"
            );
        }

        cx.simulate_resize(gpui_kit::size(super::px(240.), super::px(700.)));
        draw(cx);
        let bounds = cx.debug_bounds("settings-theme").unwrap();
        assert_eq!(bounds.size.width, super::px(200.));
        assert_eq!(bounds.size.height, super::px(32.));
    }

    #[gpui_kit::test]
    fn update_mode_popup_fits_full_labels_and_restores_focus(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);
        let trigger = cx.debug_bounds("settings-update-mode").unwrap();
        cx.simulate_click(trigger.center(), Modifiers::none());
        draw(cx);

        let popup = cx.debug_bounds("settings-update-mode-options").unwrap();
        assert!(popup.size.width >= trigger.size.width);
        for label in [
            "Notify only",
            "Download in background",
            "Install automatically",
            "Off",
        ] {
            let row = cx.debug_bounds(label).expect(label);
            assert_eq!(row.size.height, super::px(32.), "{label}");
        }
        assert_eq!(popup.size.height, super::px(130.));
        cx.update(|window, cx| window.press("escape", cx));
        draw(cx);
        assert!(cx.debug_bounds("settings-update-mode-options").is_none());

        cx.update(|window, cx| window.press("space", cx));
        draw(cx);
        let row = cx.debug_bounds("Download in background").unwrap();
        cx.simulate_click(row.center(), Modifiers::none());
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.update_mode.clone()),
            "download"
        );
        assert!(cx.debug_bounds("settings-update-mode-options").is_none());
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
        let (view, cx) = open_with_client_decorations(cx);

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
        scroll_to_setting(cx, "settings-update-check");
        cx.update(|window, cx| window.click("settings-update-check", cx));
        draw(cx);
        assert!(view.read_with(cx, |view, _| view.settings_message.is_some()));
        assert_eq!(
            cx.update(|window, cx| window.notifications(cx).len()),
            1,
            "a failed update check should notify"
        );
    }
}
