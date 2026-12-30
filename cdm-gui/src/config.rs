//! Settings model shared by the settings dialog and the daemon config IPC.
//!
//! The daemon owns `config.toml`; this module never writes it. It converts the
//! daemon's JSON view into editable fields and validates edits before sending
//! them back with `MSG_CONFIG_SET_V1`.

use std::path::Path;

use serde_json::{Value, json};

use crate::config_schema::{self as schema, Apply, FieldType};
use crate::model::bandwidth::{BandwidthLimit, MAX_SPEED_LIMIT};
use crate::model::default_download_folder;

pub(crate) const CATEGORY_SETTINGS: [(&str, &str); 6] = [
    ("Videos", "videos"),
    ("Audio", "audio"),
    ("Compressed", "compressed"),
    ("Documents", "documents"),
    ("Programs", "programs"),
    ("General / Other", "general"),
];

fn category_settings(config: &Value) -> serde_json::Map<String, Value> {
    let existing = group(config, "categories");
    schema::FIELDS
        .iter()
        .filter_map(|field| {
            let key = field.key.strip_prefix("categories.")?;
            let value = existing.and_then(|group| group.get(key));
            let value = match field.ty {
                FieldType::Boolean => Value::Bool(
                    value
                        .and_then(Value::as_bool)
                        .unwrap_or(schema::CATEGORIES_AUTO_ROUTE_DEFAULT),
                ),
                _ => Value::String(
                    value
                        .and_then(Value::as_str)
                        .unwrap_or(field.default)
                        .to_owned(),
                ),
            };
            Some((key.to_owned(), value))
        })
        .collect()
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UiSettings {
    pub default_directory: String,
    pub categories: serde_json::Map<String, Value>,
    pub clipboard_monitor: bool,
    pub proxy_mode: u8,
    pub proxy_url: String,
    pub proxy_username: String,
    /// Never populated from the daemon; an empty value means "keep the stored
    /// password". Typing a value replaces it.
    pub proxy_password: String,
    /// Whether the daemon reports a stored proxy password.
    pub has_stored_password: bool,
    pub theme: String,
    /// Numeric fields are kept as text so partially typed values survive a
    /// repaint; [`UiSettings::to_request_config`] validates them.
    pub max_concurrent: String,
    pub max_connections: String,
    pub connect_timeout: String,
    pub transfer_timeout: String,
    pub user_agent: String,
    pub retry_attempts: String,
    pub retry_base_delay: String,
    pub retry_max_delay: String,
    pub max_speed: BandwidthLimit,
    pub update_mode: String,
    pub update_channel: String,
    pub update_check_interval: String,
    pub update_base_url: String,
    pub update_pinned_version: String,
}

impl Default for UiSettings {
    fn default() -> Self {
        Self {
            default_directory: default_download_folder(),
            categories: category_settings(&Value::Null),
            clipboard_monitor: false,
            proxy_mode: 0,
            proxy_url: String::new(),
            proxy_username: String::new(),
            proxy_password: String::new(),
            has_stored_password: false,
            theme: schema::UI_THEME.default.to_string(),
            max_concurrent: schema::DOWNLOADS_MAX_CONCURRENT.default.to_string(),
            max_connections: schema::DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD
                .default
                .to_string(),
            connect_timeout: schema::TIMEOUTS_CONNECT_SEC.default.to_string(),
            transfer_timeout: schema::TIMEOUTS_TRANSFER_SEC.default.to_string(),
            user_agent: schema::DOWNLOADS_USER_AGENT.default.to_string(),
            retry_attempts: schema::RETRY_MAX_ATTEMPTS.default.to_string(),
            retry_base_delay: schema::RETRY_BASE_DELAY_SEC.default.to_string(),
            retry_max_delay: schema::RETRY_MAX_DELAY_SEC.default.to_string(),
            max_speed: BandwidthLimit::default(),
            update_mode: schema::UPDATE_MODE.default.to_string(),
            update_channel: env!("CDM_CHANNEL").to_string(),
            update_check_interval: schema::UPDATE_CHECK_INTERVAL_HOURS.default.to_string(),
            update_base_url: schema::UPDATE_BASE_URL.default.to_string(),
            update_pinned_version: schema::UPDATE_PINNED_VERSION.default.to_string(),
        }
    }
}

impl UiSettings {
    /// Build editable fields from the `config` object of a daemon reply.
    pub fn from_config(config: &Value) -> Self {
        let mut settings = Self {
            categories: category_settings(config),
            ..Self::default()
        };

        if let Some(downloads) = group(config, "downloads") {
            if let Some(directory) = downloads
                .get("default_directory")
                .and_then(Value::as_str)
                .filter(|directory| !directory.is_empty())
            {
                settings.default_directory = directory.to_string();
            }
            read_number(
                downloads,
                "max_concurrent",
                schema::DOWNLOADS_MAX_CONCURRENT.min,
                schema::DOWNLOADS_MAX_CONCURRENT.max,
                &mut settings.max_concurrent,
            );
            read_number(
                downloads,
                "max_connections_per_download",
                schema::DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD.min,
                schema::DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD.max,
                &mut settings.max_connections,
            );
            if let Some(agent) = downloads
                .get("user_agent")
                .and_then(Value::as_str)
                .filter(|agent| !agent.is_empty())
            {
                settings.user_agent = agent.to_string();
            }
        }
        if let Some(retry) = group(config, "retry") {
            read_number(
                retry,
                "max_attempts",
                schema::RETRY_MAX_ATTEMPTS.min,
                schema::RETRY_MAX_ATTEMPTS.max,
                &mut settings.retry_attempts,
            );
            read_number(
                retry,
                "base_delay_sec",
                schema::RETRY_BASE_DELAY_SEC.min,
                schema::RETRY_BASE_DELAY_SEC.max,
                &mut settings.retry_base_delay,
            );
            read_number(
                retry,
                "max_delay_sec",
                schema::RETRY_MAX_DELAY_SEC.min,
                schema::RETRY_MAX_DELAY_SEC.max,
                &mut settings.retry_max_delay,
            );
            // The daemon clamps the maximum delay up to the base delay.
            let base = settings.retry_base_delay.parse::<i64>().unwrap_or(1);
            let maximum = settings.retry_max_delay.parse::<i64>().unwrap_or(base);
            if maximum < base {
                settings.retry_max_delay = base.to_string();
            }
        }
        if let Some(bytes) = group(config, "throttle")
            .and_then(|throttle| throttle.get("max_speed_bytes_per_sec"))
            .and_then(Value::as_u64)
            .filter(|&bytes| bytes <= MAX_SPEED_LIMIT)
        {
            settings.max_speed = BandwidthLimit::from_bytes(bytes);
        }
        if let Some(timeouts) = group(config, "timeouts") {
            read_number(
                timeouts,
                "connect_sec",
                schema::TIMEOUTS_CONNECT_SEC.min,
                schema::TIMEOUTS_CONNECT_SEC.max,
                &mut settings.connect_timeout,
            );
            read_number(
                timeouts,
                "transfer_sec",
                schema::TIMEOUTS_TRANSFER_SEC.min,
                schema::TIMEOUTS_TRANSFER_SEC.max,
                &mut settings.transfer_timeout,
            );
        }
        if let Some(ui) = group(config, "ui") {
            if let Some(monitor) = ui.get("clipboard_monitor").and_then(Value::as_bool) {
                settings.clipboard_monitor = monitor;
            }
            if let Some(theme) = ui
                .get("theme")
                .and_then(Value::as_str)
                .filter(|theme| schema::UI_THEME_CHOICES.contains(theme))
            {
                settings.theme = theme.to_string();
            }
        }
        if let Some(proxy) = group(config, "proxy") {
            if let Some(mode) = proxy.get("mode").and_then(Value::as_u64)
                && (schema::PROXY_MODE.min as u64..=schema::PROXY_MODE.max as u64).contains(&mode)
            {
                settings.proxy_mode = mode as u8;
            }
            if let Some(url) = proxy.get("url").and_then(Value::as_str) {
                settings.proxy_url = url.to_string();
            }
            if let Some(username) = proxy.get("username").and_then(Value::as_str) {
                settings.proxy_username = username.to_string();
            }
            settings.has_stored_password = proxy
                .get("has_password")
                .and_then(Value::as_bool)
                .unwrap_or(false);
        }
        if let Some(update) = group(config, "update") {
            if let Some(mode) = update.get("mode").and_then(Value::as_str)
                && schema::UPDATE_MODE_CHOICES.contains(&mode)
            {
                settings.update_mode = mode.to_string();
            }
            if let Some(channel) = update.get("channel").and_then(Value::as_str)
                && schema::UPDATE_CHANNEL_CHOICES.contains(&channel)
            {
                settings.update_channel = channel.to_string();
            }
            read_number(
                update,
                "check_interval_hours",
                schema::UPDATE_CHECK_INTERVAL_HOURS.min,
                schema::UPDATE_CHECK_INTERVAL_HOURS.max,
                &mut settings.update_check_interval,
            );
            if let Some(url) = update.get("base_url").and_then(Value::as_str) {
                settings.update_base_url = url.to_string();
            }
            if let Some(version) = update.get("pinned_version").and_then(Value::as_str) {
                settings.update_pinned_version = version.to_string();
            }
        }

        settings
    }

    /// Validate the edited fields and return the JSON groups to send.
    ///
    /// Groups the dialog does not edit (post actions, security) are omitted;
    /// the daemon preserves their stored values.
    pub fn to_request_config(&self) -> Result<Value, String> {
        let config = self.request_config()?;
        crate::platform::validate_download_directory(Path::new(&self.default_directory))?;
        Ok(config)
    }

    /// Validate draft values without creating directories or contacting the daemon.
    pub(crate) fn validate_draft(&self) -> Result<(), String> {
        self.validate()?;
        let path = Path::new(&self.default_directory);
        if !path.is_absolute() {
            return Err("The default download directory must be an absolute path.".into());
        }
        crate::platform::validate_download_path(path)
    }

    fn request_config(&self) -> Result<Value, String> {
        let values = self.validate()?;
        let mut proxy = json!({
            "mode": self.proxy_mode,
            "url": self.proxy_url,
            "username": self.proxy_username,
        });
        if !self.proxy_password.is_empty() {
            proxy["password"] = json!(self.proxy_password);
        }
        Ok(json!({
            "categories": self.categories,
            "downloads": {
                "default_directory": self.default_directory,
                "max_concurrent": values.max_concurrent,
                "max_connections_per_download": values.max_connections,
                "user_agent": self.user_agent,
            },
            "retry": {
                "max_attempts": values.retry_attempts,
                "base_delay_sec": values.retry_base_delay,
                "max_delay_sec": values.retry_max_delay,
            },
            "throttle": {
                "max_speed_bytes_per_sec": values.max_speed,
            },
            "timeouts": {
                "connect_sec": values.connect_timeout,
                "transfer_sec": values.transfer_timeout,
            },
            "ui": {
                "clipboard_monitor": self.clipboard_monitor,
                "theme": self.theme,
            },
            "update": {
                "mode": self.update_mode,
                "channel": self.update_channel,
                "check_interval_hours": values.update_check_interval,
                "base_url": self.update_base_url,
                "pinned_version": self.update_pinned_version,
            },
            "proxy": proxy,
        }))
    }

    fn validate(&self) -> Result<ValidatedSettings, String> {
        for (label, key) in CATEGORY_SETTINGS {
            if let Some(folder) = self
                .categories
                .get(&format!("{key}_folder"))
                .and_then(Value::as_str)
                && (folder.trim() != folder
                    || folder.ends_with('.')
                    || folder.contains(['/', '\\', ':', '<', '>', '|', '"', '?', '*']))
            {
                return Err(format!("Enter a single subfolder name for {label}."));
            }
        }
        if self.default_directory.trim().is_empty() {
            return Err("Choose a default download directory.".to_string());
        }
        if i64::from(self.proxy_mode) < schema::PROXY_MODE.min
            || i64::from(self.proxy_mode) > schema::PROXY_MODE.max
        {
            return Err("Choose a valid proxy mode.".to_string());
        }
        if self.proxy_mode != 0 && !valid_proxy_url(&self.proxy_url) {
            return Err("Proxy URL must include a scheme and host.".to_string());
        }
        if !schema::UI_THEME_CHOICES.contains(&self.theme.as_str()) {
            return Err("Choose a valid theme.".to_string());
        }
        if self.user_agent.trim().is_empty() {
            return Err("User agent must not be empty.".to_string());
        }
        if self.user_agent.len() > schema::DOWNLOADS_USER_AGENT.max_len {
            return Err(format!(
                "User agent must be at most {} characters.",
                schema::DOWNLOADS_USER_AGENT.max_len
            ));
        }
        let field = schema::DOWNLOADS_MAX_CONCURRENT;
        let max_concurrent =
            parse_range(&self.max_concurrent, field.min, field.max).ok_or_else(|| {
                format!(
                    "Maximum concurrent downloads must be between {} and {}.",
                    field.min, field.max
                )
            })?;
        let field = schema::DOWNLOADS_MAX_CONNECTIONS_PER_DOWNLOAD;
        let max_connections =
            parse_range(&self.max_connections, field.min, field.max).ok_or_else(|| {
                format!(
                    "Connections per download must be between {} and {}.",
                    field.min, field.max
                )
            })?;
        let field = schema::TIMEOUTS_CONNECT_SEC;
        let connect_timeout =
            parse_range(&self.connect_timeout, field.min, field.max).ok_or_else(|| {
                format!(
                    "Connect timeout must be between {} and {} seconds.",
                    field.min, field.max
                )
            })?;
        let field = schema::TIMEOUTS_TRANSFER_SEC;
        let transfer_timeout = parse_range(&self.transfer_timeout, field.min, field.max)
            .ok_or_else(|| {
                format!(
                    "Transfer timeout must be between {} and {} seconds.",
                    field.min, field.max
                )
            })?;
        let field = schema::RETRY_MAX_ATTEMPTS;
        let retry_attempts =
            parse_range(&self.retry_attempts, field.min, field.max).ok_or_else(|| {
                format!(
                    "Maximum retry attempts must be between {} and {}.",
                    field.min, field.max
                )
            })?;
        let field = schema::RETRY_BASE_DELAY_SEC;
        let retry_base_delay = parse_range(&self.retry_base_delay, field.min, field.max)
            .ok_or_else(|| {
                format!(
                    "Retry base delay must be between {} and {} seconds.",
                    field.min, field.max
                )
            })?;
        let field = schema::RETRY_MAX_DELAY_SEC;
        let retry_max_delay =
            parse_range(&self.retry_max_delay, field.min, field.max).ok_or_else(|| {
                format!(
                    "Retry maximum delay must be between {} and {} seconds.",
                    field.min, field.max
                )
            })?;
        if retry_max_delay < retry_base_delay {
            return Err("Retry maximum delay must not be shorter than the base delay.".to_string());
        }
        let max_speed = self
            .max_speed
            .bytes_per_sec()
            .map_err(|error| error.message().to_string())?;
        let field = schema::UPDATE_CHECK_INTERVAL_HOURS;
        let update_check_interval = parse_range(&self.update_check_interval, field.min, field.max)
            .ok_or_else(|| {
                format!(
                    "Update check interval must be between {} and {} hours.",
                    field.min, field.max
                )
            })?;
        if self.update_base_url.len() > schema::UPDATE_BASE_URL.max_len {
            return Err(format!(
                "Update manifest URL must be at most {} characters.",
                schema::UPDATE_BASE_URL.max_len
            ));
        }
        if !self.update_pinned_version.is_empty()
            && (!valid_semver(&self.update_pinned_version)
                || self.update_pinned_version.len() > schema::UPDATE_PINNED_VERSION.max_len)
        {
            return Err("Pinned version must be SemVer, or empty.".to_string());
        }
        Ok(ValidatedSettings {
            max_concurrent,
            max_connections,
            connect_timeout,
            transfer_timeout,
            retry_attempts,
            retry_base_delay,
            retry_max_delay,
            max_speed,
            update_check_interval,
        })
    }
}

struct ValidatedSettings {
    max_concurrent: i64,
    max_connections: i64,
    connect_timeout: i64,
    transfer_timeout: i64,
    retry_attempts: i64,
    retry_base_delay: i64,
    retry_max_delay: i64,
    max_speed: u64,
    update_check_interval: i64,
}

/// Parse a config reply (`{"ok":true,"version":N,"config":{...}}`) into the
/// editable settings plus the version used for optimistic concurrency.
pub fn parse_config_response(response: &Value) -> Result<(u64, UiSettings), String> {
    let ok = response.get("ok").and_then(Value::as_bool).unwrap_or(false);
    if !ok {
        let message = response
            .get("error")
            .and_then(Value::as_str)
            .unwrap_or("The daemon rejected the settings.");
        if message == "Configuration values are out of range" {
            return Err(
                "The daemon rejected these settings. Check that the download directory is allowed and review the changed values.".into(),
            );
        }
        return Err(message.to_string());
    }
    let version = response
        .get("version")
        .and_then(Value::as_u64)
        .ok_or_else(|| "The daemon reply has no settings version.".to_string())?;
    let config = response
        .get("config")
        .ok_or_else(|| "The daemon reply has no settings object.".to_string())?;
    Ok((version, UiSettings::from_config(config)))
}

/// Build the `MSG_CONFIG_SET_V1` request for an edited settings snapshot.
pub fn config_request(base_version: u64, config: Value) -> Value {
    json!({
        "base_version": base_version,
        "config": config,
    })
}

/// Human-readable label generated from the schema, including a range hint for
/// integer fields. Falls back to the key when metadata is missing.
pub fn field_label(key: &str) -> String {
    let Some(field) = schema::field(key) else {
        return key.to_string();
    };
    match field.ty {
        FieldType::Integer if !field.choices.is_empty() => {
            format!("{} ({})", field.label, field.choices.join(", "))
        }
        FieldType::Integer => {
            format!("{} ({}-{})", field.label, field.min, field.max)
        }
        FieldType::String | FieldType::Boolean => field.label.to_string(),
    }
}

/// Short note explaining when a change takes effect, or `None` for hot fields.
pub fn apply_hint(key: &str) -> Option<&'static str> {
    let field = schema::field(key)?;
    if field.restart_required {
        return Some("Restart cdm to apply this change.");
    }
    match field.apply {
        Apply::New => Some("Applies to new downloads."),
        Apply::Restart => Some("Restart cdm to apply this change."),
        Apply::Hot => None,
    }
}

fn group<'a>(value: &'a Value, key: &str) -> Option<&'a Value> {
    value.get(key).filter(|group| group.is_object())
}

/// Read an integer within `min..=max`, replacing `out` only when valid.
fn read_number(table: &Value, key: &str, min: i64, max: i64, out: &mut String) {
    if let Some(value) = table.get(key).and_then(Value::as_i64)
        && (min..=max).contains(&value)
    {
        *out = value.to_string();
    }
}

/// Whole-number parsing for the settings text fields.
fn parse_range(text: &str, min: i64, max: i64) -> Option<i64> {
    let trimmed = text.trim_start();
    if trimmed.is_empty() {
        return None;
    }
    let value = trimmed.parse::<i64>().ok()?;
    (min..=max).contains(&value).then_some(value)
}

fn valid_proxy_url(url: &str) -> bool {
    let Some((scheme, remainder)) = url.split_once("://") else {
        return false;
    };
    if !scheme
        .chars()
        .next()
        .is_some_and(|first| first.is_ascii_alphabetic())
        || !scheme.chars().all(|character| {
            character.is_ascii_alphanumeric() || matches!(character, '+' | '-' | '.')
        })
    {
        return false;
    }
    let Some(host) = remainder.split(['/', '?', '#']).next() else {
        return false;
    };
    !host.is_empty() && !host.starts_with(':')
}

/// Minimal SemVer 2.0 validation for the pin field. The daemon performs the
/// authoritative check; this keeps obvious typos out of the request.
fn valid_semver(text: &str) -> bool {
    let (core_and_pre, build) = match text.split_once('+') {
        Some((left, right)) => (left, Some(right)),
        None => (text, None),
    };
    if let Some(build) = build
        && !valid_dot_identifiers(build, false)
    {
        return false;
    }
    let (core, prerelease) = match core_and_pre.split_once('-') {
        Some((left, right)) => (left, Some(right)),
        None => (core_and_pre, None),
    };
    if let Some(prerelease) = prerelease
        && !valid_dot_identifiers(prerelease, true)
    {
        return false;
    }
    let parts: Vec<&str> = core.split('.').collect();
    parts.len() == 3
        && parts.iter().all(|part| {
            !part.is_empty()
                && part.chars().all(|character| character.is_ascii_digit())
                && (part == &"0" || !part.starts_with('0'))
        })
}

fn valid_dot_identifiers(text: &str, reject_numeric_leading_zero: bool) -> bool {
    !text.is_empty()
        && text.split('.').all(|part| {
            !part.is_empty()
                && part
                    .chars()
                    .all(|character| character.is_ascii_alphanumeric() || character == '-')
                && !(reject_numeric_leading_zero
                    && part.len() > 1
                    && part.starts_with('0')
                    && part.chars().all(|character| character.is_ascii_digit()))
        })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::platform::test_download_directory;

    #[test]
    fn proxy_url_requires_scheme_and_host() {
        assert!(valid_proxy_url("http://localhost:8080"));
        assert!(valid_proxy_url("socks5://127.0.0.1:1080"));
        assert!(!valid_proxy_url("localhost:8080"));
        assert!(!valid_proxy_url("http:///path"));
    }

    #[test]
    fn pinned_version_validation_accepts_semver_only() {
        assert!(valid_semver("0.3.1"));
        assert!(valid_semver("0.3.1-rc1"));
        assert!(valid_semver("1.0.0-rc.2+build.7"));
        assert!(!valid_semver(""));
        assert!(!valid_semver("v1.0.0"));
        assert!(!valid_semver("1.0"));
        assert!(!valid_semver("1.0.0-"));
        assert!(!valid_semver("1.0.0+bad_build"));
    }

    #[test]
    fn config_reply_populates_fields_and_version() {
        let response = json!({
            "ok": true,
            "version": 12,
            "config": {
                "downloads": {
                    "default_directory": "/tmp",
                    "max_concurrent": 6,
                    "max_connections_per_download": 4,
                    "user_agent": "test/1"
                },
                "retry": {"max_attempts": 7, "base_delay_sec": 3, "max_delay_sec": 30},
                "throttle": {"max_speed_bytes_per_sec": 2048},
                "timeouts": {"connect_sec": 20, "transfer_sec": 90},
                "ui": {"clipboard_monitor": true, "theme": "dark"},
                "proxy": {"mode": 1, "url": "http://proxy:8080", "username": "u", "has_password": true}
            }
        });
        let (version, settings) = parse_config_response(&response).unwrap();
        assert_eq!(version, 12);
        assert_eq!(settings.default_directory, "/tmp");
        assert_eq!(settings.max_concurrent, "6");
        assert_eq!(settings.max_connections, "4");
        assert_eq!(settings.user_agent, "test/1");
        assert_eq!(settings.retry_attempts, "7");
        assert_eq!(settings.max_speed.bytes_per_sec(), Ok(2048));
        assert_eq!(settings.connect_timeout, "20");
        assert!(settings.clipboard_monitor);
        assert_eq!(settings.theme, "dark");
        assert_eq!(settings.proxy_mode, 1);
        assert!(settings.has_stored_password);
        assert!(settings.proxy_password.is_empty());
    }

    #[test]
    fn config_reply_error_is_reported() {
        let response = json!({"ok": false, "version": 3, "error": "nope"});
        assert_eq!(parse_config_response(&response).unwrap_err(), "nope");
    }

    #[test]
    fn request_omits_password_when_field_is_empty() {
        let settings = UiSettings {
            default_directory: test_download_directory().into(),
            ..UiSettings::default()
        };
        let config = settings.request_config().unwrap();
        assert!(config["proxy"].get("password").is_none());
        assert!(config.get("post_actions").is_none());
    }

    #[test]
    fn request_includes_new_password() {
        let settings = UiSettings {
            default_directory: test_download_directory().into(),
            proxy_password: "secret".to_string(),
            ..UiSettings::default()
        };
        let config = settings.request_config().unwrap();
        assert_eq!(config["proxy"]["password"], "secret");
    }

    #[test]
    fn request_rejects_out_of_range_numbers() {
        let settings = UiSettings {
            default_directory: test_download_directory().into(),
            max_concurrent: "0".to_string(),
            ..UiSettings::default()
        };
        assert!(
            settings
                .request_config()
                .unwrap_err()
                .contains("Maximum concurrent downloads")
        );
    }

    #[test]
    fn generated_schema_constants_match_the_reference_defaults() {
        assert_eq!(schema::SCHEMA_VERSION, 3);
        assert_eq!(schema::DOWNLOADS_MAX_CONCURRENT.default, 3);
        assert_eq!(schema::DOWNLOADS_MAX_CONCURRENT.min, 1);
        assert_eq!(schema::DOWNLOADS_MAX_CONCURRENT.max, 64);
        assert_eq!(schema::DOWNLOADS_USER_AGENT.default, "cdm/0.1");
        assert_eq!(schema::RETRY_MAX_ATTEMPTS.default, 5);
        assert_eq!(schema::UI_THEME.default, "system");
        assert_eq!(schema::UI_THEME_CHOICES, &["system", "light", "dark"]);
    }

    #[test]
    fn schema_metadata_drives_labels_and_apply_hints() {
        let field = schema::field("downloads.max_concurrent").expect("generated metadata");
        assert_eq!(field.label, "Maximum concurrent downloads");
        assert_eq!(field.ty, FieldType::Integer);
        assert_eq!(field.apply, Apply::Hot);
        assert_eq!(
            field_label("downloads.max_concurrent"),
            "Maximum concurrent downloads (1-64)"
        );

        assert_eq!(
            field_label("downloads.max_connections_per_download"),
            "Connections per download (1-16)"
        );
        assert_eq!(
            apply_hint("downloads.max_connections_per_download"),
            Some("Applies to new downloads.")
        );
        assert_eq!(apply_hint("downloads.max_concurrent"), None);
        assert_eq!(
            apply_hint("log.format"),
            Some("Restart cdm to apply this change.")
        );
        assert_eq!(field_label("missing.key"), "missing.key");

        let theme = schema::field("ui.theme").expect("theme metadata");
        assert_eq!(theme.choices, &["system", "light", "dark"]);
    }

    #[test]
    fn golden_fixture_round_trips_editable_fields() {
        let golden: Value =
            serde_json::from_str(include_str!("../../tests/fixtures/config_golden.json"))
                .expect("golden config JSON");
        assert_eq!(golden["config_version"], json!(schema::SCHEMA_VERSION));

        let settings = UiSettings {
            default_directory: test_download_directory().into(),
            ..UiSettings::from_config(&golden)
        };
        assert_eq!(settings.max_concurrent, "6");
        assert_eq!(settings.max_connections, "4");
        assert_eq!(settings.user_agent, "cdm-schema-test/1.0");
        assert_eq!(settings.retry_attempts, "7");
        assert_eq!(settings.retry_base_delay, "3");
        assert_eq!(settings.retry_max_delay, "42");
        assert_eq!(settings.max_speed.bytes_per_sec(), Ok(1048576));
        assert_eq!(settings.connect_timeout, "15");
        assert_eq!(settings.transfer_timeout, "120");
        assert!(settings.clipboard_monitor);
        assert_eq!(settings.theme, "light");
        assert_eq!(settings.proxy_mode, 1);
        assert_eq!(settings.proxy_url, "http://127.0.0.1:3128");
        assert_eq!(settings.proxy_username, "fixture-user");
        assert!(settings.has_stored_password);
        assert!(settings.proxy_password.is_empty());
        assert_eq!(settings.update_mode, "download");
        assert_eq!(settings.update_channel, "rc");
        assert_eq!(settings.update_check_interval, "6");
        assert_eq!(
            settings.update_base_url,
            "https://updates.example.test/rc.json"
        );
        assert_eq!(settings.update_pinned_version, "0.3.1-rc1");

        let request = settings.request_config().expect("round-trip request");
        for group in [
            "downloads",
            "retry",
            "throttle",
            "timeouts",
            "ui",
            "update",
            "proxy",
        ] {
            let actual = request[group].as_object().expect("request group");
            let expected = golden[group].as_object().expect("golden group");
            for (key, value) in expected {
                // has_password is a GET-only flag.
                if key == "has_password" {
                    continue;
                }
                assert_eq!(
                    actual.get(key),
                    Some(value),
                    "round-trip mismatch for {group}.{key}"
                );
            }
        }
    }
}
