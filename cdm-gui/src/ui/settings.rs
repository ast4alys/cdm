//! Workspace settings with a discardable draft and live theme preview.

use std::time::Duration;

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
    Context, Div, Entity, Render, SharedString, Subscription, WeakEntity, Window, div, prelude::*,
    px, rems,
};

use super::RootView;
use super::bandwidth::{BandwidthControl, Scope};
use super::forms::{new_input, normalize, sync_input};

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
    Category(&'static str, usize),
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
            Self::Category(_, capacity) => capacity + 1,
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
            Self::Category(key, _) => {
                settings.categories.insert(key.into(), value.into());
            }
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
                            self.watch_clipboard(settings.clipboard_monitor, cx);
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

    pub(super) fn settings_dirty(&self) -> bool {
        self.settings_original
            .as_ref()
            .is_some_and(|original| original != &self.settings)
    }

    pub(super) fn settings_can_save(&self) -> bool {
        self.settings_dirty() && self.settings.validate_draft().is_ok()
    }

    pub(super) fn show_settings_saved(&mut self, cx: &mut Context<Self>) {
        self.settings_saved = Some(cx.spawn(async move |root, cx| {
            cx.background_executor().timer(Duration::from_secs(3)).await;
            let _ = root.update(cx, |root, cx| {
                root.settings_saved = None;
                cx.notify();
            });
        }));
    }

    fn discard_settings_changes(&mut self, cx: &mut Context<Self>) {
        if let Some(original) = &self.settings_original {
            self.settings = original.clone();
            self.settings_message = None;
            self.settings_saved = None;
            self.apply_theme(cx);
            cx.notify();
        }
    }

    pub(crate) fn close_settings(&mut self, cx: &mut Context<Self>) {
        self.settings_open = false;
        self.settings_view = None;
        self.settings_message = None;
        self.settings_saved = None;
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
        target: super::sidebar::SidebarTarget,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if !self.settings_dirty() {
            self.cancel_settings(window, cx);
            self.activate_sidebar_target(target, window, cx);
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
                                            root.activate_sidebar_target(target, window, cx);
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
                                            if root.save_settings(cx) {
                                                root.cancel_settings(window, cx);
                                                root.activate_sidebar_target(target, window, cx);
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

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum SettingsSection {
    Appearance,
    Downloads,
    Connections,
    Categories,
    Updates,
    About,
}

impl SettingsSection {
    const fn title(self) -> &'static str {
        match self {
            Self::Appearance => "Appearance",
            Self::Downloads => "Downloads",
            Self::Connections => "Connections",
            Self::Categories => "Categories",
            Self::Updates => "Updates",
            Self::About => "About",
        }
    }

    const fn slug(self) -> &'static str {
        match self {
            Self::Appearance => "appearance",
            Self::Downloads => "downloads",
            Self::Connections => "connections",
            Self::Categories => "categories",
            Self::Updates => "updates",
            Self::About => "about",
        }
    }
}

pub(super) struct SettingsDialog {
    update_source_open: bool,
    network_open: bool,
    categories_open: bool,
    custom_fields: [Entity<InputState>; 3],
    editing_category: u32,
    category_inputs: Vec<(&'static str, Entity<InputState>)>,
    browse_focus: gpui_kit::FocusHandle,
    footer_focus: gpui_kit::FocusHandle,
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
    fn clear_category(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.editing_category = 0;
        for field in &self.custom_fields {
            sync_input(field, "", window, cx);
        }
        cx.notify();
    }

    fn commit_category(&mut self, delete: bool, window: &mut Window, cx: &mut Context<Self>) {
        let Some(root) = self.root.upgrade() else {
            return;
        };
        let [name, extensions, default_dir] = self
            .custom_fields
            .each_ref()
            .map(|field| field.read(cx).value().trim().to_string());
        let draft = crate::model::CategoryDraft {
            id: self.editing_category,
            name,
            extensions: extensions
                .split(',')
                .map(|ext| ext.trim().to_ascii_lowercase())
                .collect::<Vec<_>>()
                .join(","),
            default_dir,
        };
        let saved = root.update(cx, |root, cx| {
            let result = root
                .daemon
                .as_mut()
                .ok_or_else(|| "Daemon disconnected".to_string())
                .and_then(|daemon| {
                    if delete {
                        daemon.delete_category(draft.id)
                    } else {
                        daemon.save_category(&draft)
                    }
                    .map_err(|e| e.to_string())
                });
            let ok = result.is_ok();
            root.settings_message = result.err();
            if ok {
                root.refresh_categories();
                root.refresh_snapshot(cx);
            }
            cx.notify();
            ok
        });
        if saved {
            self.clear_category(window, cx);
        }
    }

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
        let user_agent = new_input(
            window,
            cx,
            &settings.user_agent,
            concat!("cdm/", env!("CDM_VERSION")),
        );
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

        let category_inputs = crate::config_schema::FIELDS
            .iter()
            .filter_map(|field| {
                let key = field.key.strip_prefix("categories.")?;
                if !key.ends_with("_folder") && !key.ends_with("_extensions") {
                    return None;
                }
                let input = new_input(
                    window,
                    cx,
                    settings
                        .categories
                        .get(key)
                        .and_then(serde_json::Value::as_str)
                        .unwrap_or(field.default),
                    "",
                );
                bind_input(
                    cx,
                    window,
                    &input,
                    SettingsField::Category(key, field.max_len),
                    &mut subscriptions,
                );
                Some((key, input))
            })
            .collect();
        let root_subscription = cx.observe(&root, |_, _, cx| cx.notify());

        Self {
            update_source_open: false,
            network_open: false,
            categories_open: false,
            custom_fields: ["Category name", "Extensions", "Subfolder"]
                .map(|label| new_input(window, cx, "", label)),
            editing_category: 0,
            category_inputs,
            browse_focus: cx.focus_handle(),
            footer_focus: cx.focus_handle(),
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

fn section(section: SettingsSection) -> Div {
    div().flex().flex_col().flex_shrink_0().gap_3().child(
        Text::Section
            .style(div())
            .id(SharedString::from(format!(
                "settings-section-{}",
                section.slug()
            )))
            .role(gpui_kit::Role::Heading)
            .debug_selector(move || format!("settings-section-{}", section.slug()))
            .child(section.title()),
    )
}

fn settings_group(title: &'static str) -> Div {
    div()
        .flex()
        .flex_col()
        .gap_3()
        .child(Text::Action.style(div()).child(title))
}

fn settings_row(label: &str, control: impl IntoElement, wide: bool) -> Div {
    div()
        .flex()
        .w_full()
        .when(wide, |row| row.gap_5().items_start())
        .when(!wide, |row| row.flex_col().gap_1())
        .child(
            Text::Body
                .style(div())
                .when(wide, |label| {
                    label
                        .w(SETTINGS_LABEL)
                        .flex_shrink_0()
                        .flex()
                        .items_center()
                        .min_h(px(CONTROL))
                })
                .child(label.to_owned()),
        )
        .child(div().min_w_0().flex_1().child(control))
}

fn settings_input(
    id: &'static str,
    label: &str,
    state: &Entity<InputState>,
    disabled: bool,
) -> Div {
    div().debug_selector(move || id.to_string()).w_full().child(
        components::input(id, state)
            .aria_label(label.to_owned())
            .disabled(disabled)
            .w_full(),
    )
}

impl Render for SettingsDialog {
    fn render(&mut self, window: &mut Window, cx: &mut Context<Self>) -> impl IntoElement {
        let Some(root) = self.root.upgrade() else {
            return div().id("settings-fields").size_full();
        };
        let (settings, message, update, dirty, saved) = root.read_with(cx, |root, _| {
            (
                root.settings.clone(),
                root.settings_message.clone(),
                root.model.update.clone(),
                root.settings_dirty(),
                root.settings_saved.is_some(),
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
        for &(key, ref input) in &self.category_inputs {
            if let Some(value) = settings
                .categories
                .get(key)
                .and_then(serde_json::Value::as_str)
            {
                sync_input(input, value, window, cx);
            }
        }
        for (select, label) in [
            (&self.theme, theme_label(&settings.theme)),
            (&self.proxy_mode, proxy_mode_label(settings.proxy_mode)),
            (&self.update_mode, update_mode_label(&settings.update_mode)),
            (
                &self.update_channel,
                update_channel_label(&settings.update_channel),
            ),
        ] {
            select.update(cx, |select, cx| select.sync_selected(label, cx));
        }

        let client_width = f32::from(window.viewport_size().width);
        let drawer = client_width < DRAWER_AT;
        // The drawer button occupies the same leading slot as in the downloads toolbar.
        let form_inset = INSET + if drawer { CONTROL + GAP } else { 0. };
        let trigger = root.read(cx).drawer_trigger.clone();
        let main_width = client_width
            - if client_width >= DRAWER_AT {
                SIDEBAR
            } else {
                0.
            };
        let rem = window.rem_size();
        let side_by_side =
            px(main_width - form_inset - INSET) >= SETTINGS_COLUMNS_AT.to_pixels(rem);
        let row =
            |label: &str, control: gpui_kit::AnyElement| settings_row(label, control, side_by_side);
        let directory_label = crate::config::field_label("downloads.default_directory");
        let new_downloads = crate::config::apply_hint("downloads.max_connections_per_download")
            .unwrap_or("Applies to new downloads");
        let number =
            |id, label: &str, state| settings_input(id, label, state, false).max_w(SETTINGS_NUMBER);
        let text_field =
            |id, label: &str, state| settings_input(id, label, state, false).max_w(SETTINGS_TEXT);
        let muted = cx.theme().muted_foreground;
        let border = cx.theme().border;
        let with_unit = |id, label: &str, state, unit: &'static str| {
            div()
                .flex()
                .items_center()
                .gap_2()
                .child(number(id, label, state))
                .child(Text::Help.style(div()).text_color(muted).child(unit))
                .into_any_element()
        };
        let proxy_disabled = settings.proxy_mode == 0;
        let proxy_field = |id, label: &str, state, help: Option<&'static str>| {
            row(
                label,
                div()
                    .flex()
                    .flex_col()
                    .gap_1()
                    .child(
                        settings_input(id, label, state, proxy_disabled)
                            .max_w(SETTINGS_TEXT)
                            .when(proxy_disabled, |field| field.opacity(0.8)),
                    )
                    .when_some(help, |field, help| {
                        field.child(Text::Help.style(div()).text_color(muted).child(help))
                    })
                    .into_any_element(),
            )
            .when(proxy_disabled, |row| row.text_color(muted))
        };
        let validation = settings.validate_draft();
        let can_save = dirty && validation.is_ok();
        let message = message.or_else(|| validation.err());
        let show_saved = saved && !dirty && message.is_none();
        let appearance = section(SettingsSection::Appearance)
            .child(row("Theme", self.theme.clone().into_any_element()));
        let downloads =
            section(SettingsSection::Downloads)
                .child(row(
                    "Monitor clipboard for URLs",
                    div()
                        .flex()
                        .items_center()
                        .min_h(px(CONTROL))
                        .child(
                            div().debug_selector(|| "settings-clipboard".into()).child(
                                Switch::new("settings-clipboard")
                                    .accessibility_label("Monitor clipboard for URLs")
                                    .checked(settings.clipboard_monitor)
                                    .on_change(cx.listener(|this, checked: &bool, _, cx| {
                                        this.toggle_clipboard(*checked, cx);
                                    })),
                            ),
                        )
                        .into_any_element(),
                ))
                .child(row(
                    &directory_label,
                    super::forms::destination_controls(
                        settings_input(
                            "settings-directory",
                            &directory_label,
                            &self.directory,
                            false,
                        ),
                        div().debug_selector(|| "settings-browse".into()).child(
                            components::button("settings-browse")
                                .outline()
                                .caption("Browse…")
                                .track_focus(&self.browse_focus)
                                .on_click(cx.listener(|this, _, window, cx| {
                                    this.browse_directory(window, cx)
                                })),
                        ),
                        main_width - form_inset - INSET < STACK_BROWSE_AT,
                    )
                    .max_w(SETTINGS_TEXT)
                    .into_any_element(),
                ))
                .child(row(
                    "Concurrent downloads",
                    number(
                        "settings-max-concurrent",
                        "Concurrent downloads",
                        &self.max_concurrent,
                    )
                    .into_any_element(),
                ));
        let auto_route = settings
            .categories
            .get("auto_route")
            .and_then(serde_json::Value::as_bool)
            .unwrap_or(false);
        let weak = self.root.clone();
        let categories = section(SettingsSection::Categories)
            .child(row(
                "Route to category subfolders",
                div()
                    .flex()
                    .items_center()
                    .min_h(px(CONTROL))
                    .child(
                        Switch::new("category-auto-route")
                            .accessibility_label("Route to category subfolders")
                            .checked(auto_route)
                            .on_change(move |checked, _, cx| {
                                let _ = weak.update(cx, |root, cx| {
                                    root.settings
                                        .categories
                                        .insert("auto_route".into(), (*checked).into());
                                    cx.notify();
                                });
                            }),
                    )
                    .into_any_element(),
            ))
            .child(
                components::disclosure(
                    "category-rules",
                    "Edit category rules",
                    self.categories_open,
                )
                .on_click(cx.listener(|this, _, _, cx| {
                    this.categories_open = !this.categories_open;
                    cx.notify();
                })),
            )
            .when(self.categories_open, |section| {
                section
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(muted)
                            .child("Comma-separated file extensions without dots."),
                    )
                    .children(crate::config::CATEGORY_SETTINGS.map(|(label, key)| {
                        let fields = [("extensions", "Extensions"), ("folder", "Subfolder")];
                        settings_group(label)
                            .mt_2()
                            .children(fields.into_iter().filter_map(|(field, field_label)| {
                                let name = format!("{key}_{field}");
                                let (id, input) =
                                    self.category_inputs.iter().find(|(id, _)| *id == name)?;
                                Some(row(
                                    field_label,
                                    text_field(id, &format!("{label} {field_label}"), input)
                                        .into_any_element(),
                                ))
                            }))
                    }))
                    .child(
                        settings_group("Custom categories")
                            .children(
                                root.read(cx)
                                    .model
                                    .downloads
                                    .categories()
                                    .iter()
                                    .filter(|category| category.is_custom())
                                    .map(|category| {
                                        let category = category.clone();
                                        components::button(("edit-category", category.id as usize))
                                            .outline()
                                            .caption(category.name.clone())
                                            .on_click(cx.listener(move |this, _, window, cx| {
                                                this.editing_category = category.id;
                                                for (input, value) in
                                                    this.custom_fields.iter().zip([
                                                        &category.name,
                                                        &category.extensions,
                                                        &category.default_dir,
                                                    ])
                                                {
                                                    sync_input(input, value, window, cx);
                                                }
                                                cx.notify();
                                            }))
                                    }),
                            )
                            .children(
                                [
                                    ("custom-name", "Name"),
                                    ("custom-extensions", "Extensions"),
                                    ("custom-folder", "Subfolder"),
                                ]
                                .into_iter()
                                .zip(&self.custom_fields)
                                .map(|((id, label), input)| {
                                    row(label, text_field(id, label, input).into_any_element())
                                }),
                            )
                            .child(
                                components::button("save-custom-category")
                                    .caption(if self.editing_category == 0 {
                                        "Add category"
                                    } else {
                                        "Save category"
                                    })
                                    .on_click(cx.listener(|this, _, window, cx| {
                                        this.commit_category(false, window, cx)
                                    })),
                            )
                            .when(self.editing_category != 0, |group| {
                                group
                                    .child(
                                        components::button("delete-custom-category")
                                            .caption("Delete and reassign to General")
                                            .on_click(cx.listener(|this, _, window, cx| {
                                                this.commit_category(true, window, cx)
                                            })),
                                    )
                                    .child(
                                        components::button("clear-custom-category")
                                            .caption("New category")
                                            .on_click(cx.listener(|this, _, window, cx| {
                                                this.clear_category(window, cx)
                                            })),
                                    )
                            }),
                    )
            });
        let connections = section(SettingsSection::Connections)
            .child(row(
                "Connections per download",
                div()
                    .flex()
                    .flex_col()
                    .gap(px(LABEL_GAP))
                    .child(number(
                        "settings-max-connections",
                        "Connections per download",
                        &self.max_connections,
                    ))
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(muted)
                            .child(new_downloads),
                    )
                    .into_any_element(),
            ))
            .child(
                components::disclosure("settings-extra", "Network & proxy", self.network_open)
                    .on_click(cx.listener(|this, _, _, cx| {
                        this.network_open = !this.network_open;
                        cx.notify();
                    })),
            )
            .when(self.network_open, |connections| {
                connections.child(
                    div()
                        .flex()
                        .flex_col()
                        .gap_5()
                        .child(
                            settings_group("Timeouts and identification")
                                .child(row(
                                    "Connect timeout",
                                    with_unit(
                                        "settings-connect-timeout",
                                        "Connect timeout",
                                        &self.connect_timeout,
                                        "seconds",
                                    ),
                                ))
                                .child(row(
                                    "Transfer timeout",
                                    with_unit(
                                        "settings-transfer-timeout",
                                        "Transfer timeout",
                                        &self.transfer_timeout,
                                        "seconds",
                                    ),
                                ))
                                .child(row(
                                    "User agent",
                                    text_field(
                                        "settings-user-agent",
                                        "User agent",
                                        &self.user_agent,
                                    )
                                    .into_any_element(),
                                )),
                        )
                        .child(
                            settings_group("Retries")
                                .child(row(
                                    "Maximum attempts",
                                    number(
                                        "settings-retry-attempts",
                                        "Maximum attempts",
                                        &self.retry_attempts,
                                    )
                                    .into_any_element(),
                                ))
                                .child(row(
                                    "Base delay",
                                    with_unit(
                                        "settings-retry-base",
                                        "Base delay",
                                        &self.retry_base,
                                        "seconds",
                                    ),
                                ))
                                .child(row(
                                    "Maximum delay",
                                    with_unit(
                                        "settings-retry-max",
                                        "Maximum delay",
                                        &self.retry_max,
                                        "seconds",
                                    ),
                                )),
                        )
                        .child(settings_group("Bandwidth").child(row(
                            "Limit speed",
                            self.max_speed.clone().into_any_element(),
                        )))
                        .child(
                            settings_group("Proxy")
                                .child(row(
                                    "Proxy mode",
                                    self.proxy_mode.clone().into_any_element(),
                                ))
                                .child(proxy_field(
                                    "settings-proxy-url",
                                    "Proxy URL",
                                    &self.proxy_url,
                                    None,
                                ))
                                .child(proxy_field(
                                    "settings-proxy-user",
                                    "Username",
                                    &self.proxy_user,
                                    None,
                                ))
                                .child(proxy_field(
                                    "settings-proxy-password",
                                    "Password",
                                    &self.proxy_password,
                                    (!proxy_disabled && settings.has_stored_password).then_some(
                                        "Leave the password empty to keep the stored value.",
                                    ),
                                )),
                        ),
                )
            });
        let updates = section(SettingsSection::Updates)
            .child(row(
                "Update mode",
                div()
                    .flex()
                    .flex_col()
                    .gap_1()
                    .child(self.update_mode.clone())
                    .when(settings.update_mode == "auto", |control| {
                        control.child(Text::Help.style(div()).child(
                            "Downloads and verifies eligible updates. Installing requires confirmation because cdm must restart.",
                        ))
                    })
                    .child(
                        Text::Help.style(div()).child(
                            "Package-managed installs show upgrade instructions. Source and unknown installs use manual checks.",
                        ),
                    )
                    .into_any_element(),
            ))
            .child(row(
                "Release channel",
                self.update_channel.clone().into_any_element(),
            ))
            .child(row(
                "Check interval",
                with_unit(
                    "settings-update-interval",
                    "Check interval",
                    &self.update_interval,
                    "hours",
                ),
            ))
            .child(row(
                "Manual update check",
                div()
                    .flex()
                    .items_center()
                    .gap_3()
                    .flex_wrap()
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
                    .child(Text::Help.style(div()).text_color(muted).child(
                        update.as_ref().map_or_else(
                            || "Never checked".to_owned(),
                            |update| {
                                format!(
                                    "Last checked {}",
                                    crate::model::format_epoch_utc(update.last_check)
                                )
                            },
                        ),
                    ))
                    .into_any_element(),
            ))
            .child(
                components::disclosure(
                    "update-advanced",
                    "Update source & pinning",
                    self.update_source_open,
                )
                .on_click(cx.listener(|this, _, _, cx| {
                    this.update_source_open = !this.update_source_open;
                    cx.notify();
                })),
            )
            .when(self.update_source_open, |section| {
                section
                    .child(row(
                        "Manifest URL",
                        text_field(
                            "settings-update-base-url",
                            "Manifest URL",
                            &self.update_base_url,
                        )
                        .into_any_element(),
                    ))
                    .child(row(
                        "Pinned version",
                        text_field(
                            "settings-update-pinned",
                            "Pinned version",
                            &self.update_pinned_version,
                        )
                        .max_w(rems(14.))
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
        let about = section(SettingsSection::About)
            .child(row(
                "Installed version",
                div()
                    .flex()
                    .items_center()
                    .min_h(px(CONTROL))
                    .child(Text::Metric.style(div()).child(env!("CDM_VERSION")))
                    .into_any_element(),
            ))
            .child(row(
                "Release notes",
                div()
                    .flex()
                    .items_center()
                    .min_h(px(CONTROL))
                    .child(
                        gpui_kit::component::link::Link::new("release-notes")
                            .href(notes)
                            .child("View release notes"),
                    )
                    .into_any_element(),
            ));
        let discard = self.root.clone();
        let save = self.root.clone();
        let discard_focus = self.footer_focus.clone();
        let save_focus = self.footer_focus.clone();

        let header = div()
            .debug_selector(|| "settings-header".into())
            .flex()
            .flex_shrink_0()
            .items_center()
            .gap(px(GAP))
            .px(px(INSET))
            .pt(px(SECTION))
            .pb_3()
            .when(drawer, |header| {
                let root = self.root.clone();
                header.child(
                    components::icon_target(
                        "navigation",
                        gpui_kit::assets::IconName::Menu,
                        "Navigation",
                        false,
                    )
                    .track_focus(&trigger)
                    .on_click(move |_, window, cx| {
                        if let Some(root) = root.upgrade() {
                            root.update(cx, |root, cx| root.toggle_drawer(window, cx));
                        }
                    }),
                )
            })
            .child(
                div()
                    .min_w_0()
                    .flex()
                    .flex_col()
                    .gap_1()
                    .child(
                        Text::Title
                            .style(div())
                            .id("settings-title")
                            .role(gpui_kit::Role::Heading)
                            .debug_selector(|| "settings-title".into())
                            .child("Settings"),
                    )
                    .child(
                        Text::Help
                            .style(div())
                            .debug_selector(|| "settings-subtitle".into())
                            .text_color(muted)
                            .child("Configure downloads, connections, categories, and updates."),
                    ),
            );
        let footer = div()
            .id("settings-footer")
            .debug_selector(|| "settings-footer".into())
            .track_focus(&self.footer_focus)
            .w_full()
            .flex()
            .flex_shrink_0()
            .items_center()
            .justify_end()
            .flex_wrap()
            .gap_2()
            .min_h(px(TOOLBAR))
            .px(px(INSET))
            .py_2()
            .border_t(px(STROKE))
            .border_color(border)
            .bg(cx.theme().background)
            .when_some(message, |footer, message| {
                let tooltip = message.clone();
                footer.child(
                    Text::Help
                        .style(div())
                        .id("settings-message")
                        .role(gpui_kit::Role::Alert)
                        .min_w_0()
                        .when(side_by_side, |message| message.flex_1())
                        .when(!side_by_side, |message| message.w_full())
                        .truncate()
                        .text_color(cx.theme().warning)
                        .tooltip(move |window, cx| {
                            gpui_kit::component::tooltip::Tooltip::new(tooltip.clone())
                                .build(window, cx)
                        })
                        .child(message),
                )
            })
            .when(show_saved, |footer| {
                footer.child(
                    Text::Help
                        .style(div())
                        .id("settings-saved")
                        .role(gpui_kit::Role::Status)
                        .debug_selector(|| "settings-saved".into())
                        .text_color(cx.theme().success)
                        .child("Saved"),
                )
            })
            .when(dirty, |footer| {
                footer.child(
                    div().debug_selector(|| "settings-discard".into()).child(
                        components::button("settings-discard")
                            .ghost()
                            .caption("Discard changes")
                            .on_click(move |_, window, cx| {
                                if let Some(root) = discard.upgrade() {
                                    root.update(cx, |root, cx| root.discard_settings_changes(cx));
                                    discard_focus.focus(window, cx);
                                }
                            }),
                    ),
                )
            })
            .child(
                div().debug_selector(|| "settings-save".into()).child(
                    components::button("settings-save")
                        .primary()
                        .caption("Save changes")
                        .disabled(!can_save)
                        .on_click(move |_, window, cx| {
                            if let Some(root) = save.upgrade()
                                && root.update(cx, |root, cx| root.save_settings(cx))
                            {
                                save_focus.focus(window, cx);
                            }
                        }),
                ),
            );

        let form_width = SETTINGS_WIDTH.to_pixels(rem) - px(form_inset + INSET);
        let scroll = div()
            .debug_selector(|| "settings-scroll".into())
            .flex_1()
            .min_w_0()
            .min_h_0()
            .flex()
            .flex_col()
            .gap_5()
            .pl(px(form_inset))
            .pr(px(INSET))
            .pt(px(GAP))
            .pb_7()
            .children(
                [appearance, downloads, connections, categories, updates].map(|section| {
                    section
                        .max_w(form_width)
                        .pb_7()
                        .border_b(px(STROKE))
                        .border_color(border)
                }),
            )
            .child(about.max_w(form_width))
            .id("settings-scroll")
            .overflow_y_scroll();

        div()
            .id("settings-fields")
            .size_full()
            .flex()
            .flex_col()
            .min_h_0()
            .bg(cx.theme().table)
            .child(header)
            .child(scroll)
            .child(footer)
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
        "download" => "Download and notify",
        "auto" => "Auto · Confirm before installing",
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
        scroll_to_setting(cx, trigger);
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
    fn settings_column_and_save_align_at_different_widths(cx: &mut TestAppContext) {
        use super::{CONTROL, DRAWER_AT, GAP, INSET, SECTION, SETTINGS_WIDTH};
        use gpui_kit::{px, size};

        let (view, cx) = open_with_client_decorations(cx);
        let handle = cx.windows()[0];
        for width in [520., 900., 1260., 1300., 1600.] {
            cx.simulate_window_resize(handle, size(px(width), px(700.)));
            draw(cx);

            cx.update(|_, cx| view.update(cx, |view, cx| view.close_settings(cx)));
            draw(cx);
            let topbar = cx.debug_bounds("topbar").unwrap();
            let add = cx.debug_bounds("action-add").unwrap();
            cx.update(|window, cx| view.update(cx, |view, cx| view.open_settings(window, cx)));
            draw(cx);

            let rem = cx.update(|window, _| window.rem_size());
            let pane = cx.debug_bounds("settings-scroll").unwrap();
            let title = cx.debug_bounds("settings-title").unwrap();
            let section = cx.debug_bounds("settings-section-appearance").unwrap();
            let header = cx.debug_bounds("settings-header").unwrap();
            let subtitle = cx.debug_bounds("settings-subtitle").unwrap();
            let save = cx.debug_bounds("settings-save").unwrap();

            let drawer_slot = if width < DRAWER_AT { CONTROL + GAP } else { 0. };
            assert_eq!(title.left(), topbar.left() + px(INSET + drawer_slot));
            assert_eq!(title.left(), section.left());
            assert!(title.top() >= header.top() + px(SECTION));
            assert!(subtitle.bottom() <= pane.top());
            assert_eq!(
                section.size.width,
                pane.size.width.min(SETTINGS_WIDTH.to_pixels(rem)) - px(2. * INSET + drawer_slot)
            );
            assert!(cx.debug_bounds("settings-outline").is_none());
            assert_eq!(save.right(), add.right());
            let footer = cx.debug_bounds("settings-footer").unwrap();
            assert_eq!(footer.left(), pane.left());
            assert_eq!(footer.right(), pane.right());
            scroll_to_setting(cx, "settings-update-check");
            assert_eq!(cx.debug_bounds("settings-footer").unwrap(), footer);
        }
    }

    #[gpui_kit::test]
    fn settings_disclosures_align_with_the_form_grid(cx: &mut TestAppContext) {
        let (_, cx) = open_with_client_decorations(cx);
        let editor_x = cx.debug_bounds("settings-update-interval").unwrap().left();
        let label_x = cx.debug_bounds("settings-title").unwrap().left();

        for (trigger, fields) in [
            (
                "category-rules",
                ["documents_extensions", "documents_folder"],
            ),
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

        let amount = cx.debug_bounds("bandwidth-amount").unwrap();
        let unit = cx.debug_bounds("bandwidth-unit").unwrap();
        assert!((100. ..=120.).contains(&f32::from(amount.size.width)));
        assert!((0. ..=8.).contains(&f32::from(unit.left() - amount.right())));
        cx.simulate_click(amount.center(), Modifiers::none());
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
    fn proxy_fields_follow_mode_and_discard_restores_the_draft(cx: &mut TestAppContext) {
        let (view, cx) = open_with_client_decorations(cx);
        let original = view.read_with(cx, |view, _| view.settings.clone());
        scroll_to_setting(cx, "settings-extra");
        cx.update(|window, cx| window.click("settings-extra", cx));
        draw(cx);

        let fields = [
            ("settings-proxy-url", "http://proxy.example:8080"),
            ("settings-proxy-user", "proxy-user"),
            ("settings-proxy-password", "proxy-password"),
        ];
        let type_in_fields = |cx: &mut gpui_kit::VisualTestContext| {
            for (id, value) in fields {
                scroll_to_setting(cx, id);
                let center = cx.debug_bounds(id).unwrap().center();
                cx.simulate_click(center, Modifiers::none());
                cx.simulate_input(value);
                draw(cx);
            }
        };
        type_in_fields(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.clone()),
            original
        );

        scroll_to_setting(cx, "settings-proxy-mode");
        choose_next(cx, "settings-proxy-mode", 1);
        assert!(!view.read_with(cx, |view, _| view.settings_can_save()));
        type_in_fields(cx);
        view.read_with(cx, |view, _| {
            assert!(view.settings_can_save());
            let config = view.settings.to_request_config().unwrap();
            assert_eq!(config["proxy"]["url"], fields[0].1);
            assert_eq!(config["proxy"]["username"], fields[1].1);
            assert_eq!(config["proxy"]["password"], fields[2].1);
        });

        scroll_to_setting(cx, "settings-proxy-mode");
        cx.update(|window, cx| window.click("settings-proxy-mode", cx));
        draw(cx);
        cx.update(|window, cx| {
            window.press("up", cx);
            window.press("enter", cx);
        });
        draw(cx);
        view.read_with(cx, |view, _| {
            assert_eq!(view.settings.proxy_mode, 0);
            assert_eq!(view.settings.proxy_url, fields[0].1);
            assert_eq!(view.settings.proxy_username, fields[1].1);
            assert_eq!(view.settings.proxy_password, fields[2].1);
        });

        cx.update(|window, cx| window.click("settings-discard", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.clone()),
            original
        );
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
    fn discard_restores_field_values_and_keeps_settings_open(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);
        let original = view.read_with(cx, |view, _| view.settings.max_concurrent.clone());
        assert!(cx.debug_bounds("settings-discard").is_none());
        let field = cx.debug_bounds("settings-max-concurrent").unwrap().center();
        cx.simulate_click(field, Modifiers::none());
        cx.simulate_keystrokes("ctrl-a backspace");
        draw(cx);
        assert!(view.read_with(cx, |view, _| view.settings_dirty()));
        assert!(!view.read_with(cx, |view, _| view.settings_can_save()));
        cx.update(|window, cx| window.click("settings-discard", cx));
        draw(cx);
        view.read_with(cx, |view, cx| {
            assert!(view.settings_open);
            assert!(!view.settings_dirty());
            let settings = view.settings_view.as_ref().unwrap().read(cx);
            assert_eq!(settings.max_concurrent.read(cx).value(), original);
        });
        assert!(cx.debug_bounds("settings-discard").is_none());
    }

    #[cfg(target_os = "linux")]
    #[gpui_kit::test]
    #[ignore = "requires a disposable daemon under CDM_TEST_SETTINGS_ROOT"]
    fn save_keeps_settings_open_and_updates_the_daemon(cx: &mut TestAppContext) {
        let fixture = std::path::PathBuf::from(
            std::env::var_os("CDM_TEST_SETTINGS_ROOT").expect("set the disposable daemon root"),
        );
        assert_eq!(
            crate::ipc::socket_path().unwrap(),
            fixture.join("run/cdm.sock")
        );
        let mut daemon = crate::daemon::DaemonClient::connect().unwrap();
        let initial_response = daemon.config_get().unwrap();
        let (version, settings) = crate::config::parse_config_response(&initial_response).unwrap();
        assert_eq!(std::path::Path::new(&settings.default_directory), fixture);
        assert_eq!(settings.max_concurrent, "3");

        let executor = cx.executor();
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.update(|window, cx| {
            view.update(cx, |view, cx| {
                view.config_version = version;
                view.settings = settings;
                view.daemon = Some(daemon);
                view.open_settings(window, cx);
            });
        });
        draw(cx);

        let edit_concurrency = |cx: &mut gpui_kit::VisualTestContext, value| {
            let field = cx.debug_bounds("settings-max-concurrent").unwrap().center();
            cx.simulate_click(field, Modifiers::none());
            cx.simulate_keystrokes("ctrl-a");
            cx.simulate_input(value);
            draw(cx);
        };
        edit_concurrency(cx, "7");
        cx.update(|window, cx| window.click("settings-save", cx));
        draw(cx);
        view.read_with(cx, |view, _| {
            assert!(view.settings_open);
            assert!(!view.settings_dirty());
            assert!(!view.settings_can_save());
            assert!(view.config_version > version);
        });
        assert!(cx.debug_bounds("settings-discard").is_none());
        assert!(cx.debug_bounds("settings-saved").is_some());
        cx.run_until_parked();
        executor.advance_clock(std::time::Duration::from_secs(4));
        draw(cx);
        assert!(cx.debug_bounds("settings-saved").is_none());

        let mut reader = crate::ipc::IpcClient::connect().unwrap();
        let mut expected = initial_response["config"].clone();
        expected["downloads"]["max_concurrent"] = 7.into();
        assert_eq!(reader.config_get().unwrap()["config"], expected);
        edit_concurrency(cx, "8");
        cx.update(|window, cx| window.click("settings-discard", cx));
        draw(cx);
        view.read_with(cx, |view, cx| {
            assert!(view.settings_open);
            assert!(!view.settings_dirty());
            let form = view.settings_view.as_ref().unwrap().read(cx);
            assert_eq!(form.max_concurrent.read(cx).value(), "7");
        });
        assert_eq!(reader.config_get().unwrap()["config"], expected);

        edit_concurrency(cx, "8");
        cx.update(|window, cx| window.click("Completed", cx));
        draw(cx);
        cx.update(|window, cx| window.click("save-and-leave", cx));
        draw(cx);
        view.read_with(cx, |view, _| {
            assert!(!view.settings_open);
            assert_eq!(
                view.model.downloads.filter.status(),
                crate::model::StatusFilter::Completed
            );
        });
        expected["downloads"]["max_concurrent"] = 8.into();
        assert_eq!(reader.config_get().unwrap()["config"], expected);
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

        let narrow_width = super::px(240.);
        cx.simulate_resize(gpui_kit::size(narrow_width, super::px(700.)));
        draw(cx);
        let bounds = cx.debug_bounds("settings-theme").unwrap();
        assert_eq!(
            bounds.size.width,
            narrow_width - super::px(2. * super::INSET + super::CONTROL + super::GAP)
        );
        assert_eq!(bounds.size.height, super::px(32.));
    }

    #[gpui_kit::test]
    fn update_mode_popup_fits_full_labels_and_restores_focus(cx: &mut TestAppContext) {
        let (view, cx) = open(cx);
        scroll_to_setting(cx, "settings-update-mode");
        let trigger = cx.debug_bounds("settings-update-mode").unwrap();
        cx.simulate_click(trigger.center(), Modifiers::none());
        draw(cx);

        let popup = cx.debug_bounds("settings-update-mode-options").unwrap();
        assert!(popup.size.width >= trigger.size.width);
        for label in [
            "Notify only",
            "Download and notify",
            "Auto · Confirm before installing",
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
        let row = cx.debug_bounds("Download and notify").unwrap();
        cx.simulate_click(row.center(), Modifiers::none());
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.update_mode.clone()),
            "download"
        );
        assert!(cx.debug_bounds("settings-update-mode-options").is_none());
    }

    #[gpui_kit::test]
    fn theme_select_previews_and_discard_restores(cx: &mut TestAppContext) {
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
        cx.update(|window, cx| window.click("settings-discard", cx));
        draw(cx);
        let (open, theme) = view.read_with(cx, |view, _| {
            (view.settings_open, view.settings.theme.clone())
        });
        assert!(open);
        assert_eq!(theme, "system");
        assert_eq!(
            cx.update(|_, cx| gpui_kit::component::Theme::global(cx).mode),
            gpui_kit::component::ThemeMode::Light,
            "discard restores the saved system theme"
        );
        choose_next(cx, "settings-theme", 1);
        assert_eq!(
            view.read_with(cx, |view, _| view.settings.theme.clone()),
            "light"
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
