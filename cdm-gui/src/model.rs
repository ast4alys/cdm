//! UI state model for the desktop client.
//!
//! Everything here is plain data plus pure transitions: no sockets, no GPUI,
//! and no window handles. The views read these values and send commands through
//! the IPC client; they never mutate daemon state directly.
//!
//! # Fidelity notes
//!
//! * Categories are bounded by the daemon category limit.
//! * [`Model::apply_snapshot`] keeps the newer v2 metrics/error from the
//!   previous snapshot when the ID still exists, and keeps the newer progress
//!   only when the status is unchanged.
//! * The v1 status update clears v2 fields and sets `eta_seconds` to
//!   [`UNKNOWN_ETA`].
//! * The search matches the file name or destination path, case-insensitively,
//!   and an empty query matches everything.

// Queue and category editing state is retained for a later surface; the
// desktop client currently exposes only the Add download flow.
#![allow(dead_code)]

pub(crate) mod bandwidth;
pub(crate) mod batch;
pub(crate) mod clipboard;
pub(crate) mod telemetry;
use crate::ipc::{AddOptions, browser::MediaSelection};
use bandwidth::{BandwidthLimit, SpeedLimitError};

use std::{collections::HashSet, fmt};

/// `IPC_CATEGORY_MAX`.
pub const MAX_CATEGORIES: usize = 256;
/// `GUI_SEARCH_CAP` minus the trailing NUL.
pub const MAX_SEARCH_CHARS: usize = 255;
/// `UINT64_MAX` in `IpcProgressV2` means "no estimate".
pub const UNKNOWN_ETA: u64 = u64::MAX;

pub(crate) fn estimated_progress_fraction(
    received: u64,
    reported: f32,
    hinted_total: u64,
    speed: u64,
    eta: u64,
) -> Option<f32> {
    if reported.is_finite() && reported > 0.0 {
        return Some(reported.min(0.99));
    }
    let total = if hinted_total > received {
        hinted_total as f64
    } else if received > 0 && speed > 0 && (1..UNKNOWN_ETA).contains(&eta) {
        received as f64 + speed as f64 * eta as f64
    } else {
        return None;
    };
    Some((received as f64 / total).min(0.99) as f32)
}

pub(crate) fn transfer_eta_seconds(
    total: u64,
    received: u64,
    speed: u64,
    estimate: u64,
) -> Option<u64> {
    if speed == 0 || (total != 0 && received >= total) {
        return None;
    }
    if (1..UNKNOWN_ETA).contains(&estimate) {
        return Some(estimate);
    }
    let remaining = total.checked_sub(received).filter(|&bytes| bytes > 0)?;
    let seconds = remaining.div_ceil(speed);
    (seconds != UNKNOWN_ETA).then_some(seconds)
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

/// Canonical download status shared by list snapshots and scheduler events.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub enum Status {
    Queued,
    Active,
    Paused,
    Done,
    Error,
    Expired,
    Canceled,
    /// Any status this build does not know about, kept verbatim.
    Unknown(String),
}

impl Status {
    pub fn parse(value: &str) -> Self {
        match value.to_ascii_uppercase().as_str() {
            "QUEUED" => Status::Queued,
            "ACTIVE" | "DOWNLOADING" => Status::Active,
            "PAUSED" => Status::Paused,
            "DONE" => Status::Done,
            "ERROR" => Status::Error,
            "ADDRESS EXPIRED" => Status::Expired,
            "CANCELED" => Status::Canceled,
            _ => Status::Unknown(value.to_string()),
        }
    }

    pub fn as_str(&self) -> &str {
        match self {
            Status::Queued => "QUEUED",
            Status::Active => "ACTIVE",
            Status::Paused => "PAUSED",
            Status::Done => "DONE",
            Status::Error => "ERROR",
            Status::Expired => "Address expired",
            Status::Canceled => "CANCELED",
            Status::Unknown(value) => value,
        }
    }

    /// `can_pause()` in the C UI: active and queued downloads can be paused.
    pub fn can_pause(&self) -> bool {
        matches!(self, Status::Active | Status::Queued)
    }

    pub fn is_done(&self) -> bool {
        matches!(self, Status::Done)
    }
}

impl fmt::Display for Status {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_str())
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TransferControl {
    Pause,
    Resume,
    Cancel,
}

impl TransferControl {
    pub fn pending_label(self) -> &'static str {
        match self {
            Self::Pause => "Pausing…",
            Self::Resume => "Resuming…",
            Self::Cancel => "Canceling…",
        }
    }

    pub fn failure_message(self) -> &'static str {
        match self {
            Self::Pause => "Could not pause the download.",
            Self::Resume => "Could not resume the download.",
            Self::Cancel => "Could not cancel the download.",
        }
    }

    pub fn awaiting_status(self, status: &Status) -> bool {
        match self {
            Self::Pause => matches!(status, Status::Active | Status::Queued),
            Self::Resume => *status == Status::Paused,
            Self::Cancel => matches!(status, Status::Active | Status::Queued | Status::Paused),
        }
    }
}

// ---------------------------------------------------------------------------
// Rows
// ---------------------------------------------------------------------------

/// One row of the download list. Mirrors `GuiRow`.
#[derive(Clone, Debug, PartialEq)]
pub struct DownloadRow {
    pub id: u32,
    /// Internal category row; `0` is the implicit default category.
    pub category_id: u32,
    pub url: String,
    pub dest_path: String,
    pub status: Status,
    pub progress: f32,
    /// True once a v2 progress event supplied byte metrics.
    pub has_v2: bool,
    pub bytes_received: u64,
    pub total_bytes: u64,
    pub speed_bps: u64,
    /// [`UNKNOWN_ETA`] when no estimate is available.
    pub eta_seconds: u64,
    pub error: String,
}

impl Default for DownloadRow {
    fn default() -> Self {
        // C zero-initializes snapshot/local rows; only v1 updates set the
        // unknown-ETA sentinel.
        Self {
            id: 0,
            category_id: 0,
            url: String::new(),
            dest_path: String::new(),
            status: Status::Queued,
            progress: 0.0,
            has_v2: false,
            bytes_received: 0,
            total_bytes: 0,
            speed_bps: 0,
            eta_seconds: 0,
            error: String::new(),
        }
    }
}

impl DownloadRow {
    pub fn new(
        id: u32,
        category_id: u32,
        url: impl Into<String>,
        dest_path: impl Into<String>,
        status: Status,
        progress: f32,
    ) -> Self {
        Self {
            id,
            category_id,
            url: url.into(),
            dest_path: dest_path.into(),
            status,
            progress,
            ..Self::default()
        }
    }

    /// Builds a row from a list-page record. `category_id` comes from the
    /// category-aware page variant (`MSG_LIST_PAGE_WITH_CATEGORY_V1`); pass
    /// `0` for the plain page.
    pub fn from_record(record: &crate::ipc::DownloadRecord, category_id: u32) -> Self {
        let mut row = Self::new(
            record.id,
            category_id,
            record.url.clone(),
            record.dest_path.clone(),
            Status::parse(&record.status),
            record.progress,
        );
        row.total_bytes = record.total_size.unwrap_or_default();
        if row.status == Status::Done {
            row.bytes_received = row.total_bytes;
        }
        row.error.clone_from(&record.error);
        row
    }

    /// Returns the daemon's estimate for an active transfer.
    pub(crate) fn active_eta_seconds(&self) -> Option<u64> {
        (self.status == Status::Active && (1..UNKNOWN_ETA).contains(&self.eta_seconds))
            .then_some(self.eta_seconds)
    }

    /// `filename_for_row()`: the last path component, falling back to the URL
    /// when the destination is empty.
    pub fn filename(&self) -> &str {
        if self.dest_path.is_empty() {
            return self.url.rsplit('/').next().unwrap_or(&self.url);
        }
        self.dest_path
            .rsplit(std::path::is_separator)
            .next()
            .unwrap_or(&self.dest_path)
    }

    /// Case-insensitive match against the file name or destination path.
    pub fn matches_search(&self, query: &str) -> bool {
        if query.is_empty() {
            return true;
        }
        contains_case_insensitive(self.filename(), query)
            || contains_case_insensitive(&self.dest_path, query)
    }

    pub fn can_pause(&self) -> bool {
        self.status.can_pause()
    }
}

/// Byte-wise `contains_case_insensitive()` from the C UI, promoted to Unicode.
fn contains_case_insensitive(haystack: &str, needle: &str) -> bool {
    if needle.is_empty() {
        return true;
    }
    haystack.to_lowercase().contains(&needle.to_lowercase())
}

// ---------------------------------------------------------------------------
// Filters
// ---------------------------------------------------------------------------

/// The four toolbar tabs (`GuiTab`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum Tab {
    #[default]
    All,
    Downloading,
    Completed,
    Queues,
}

impl Tab {
    /// `row_matches()` status half. The queues tab still matches every row in
    /// the C code; the tab only swaps the main panel.
    pub fn matches(&self, row: &DownloadRow) -> bool {
        match self {
            Tab::All | Tab::Queues => true,
            Tab::Downloading => row.can_pause() || row.status == Status::Paused,
            Tab::Completed => row.status.is_done(),
        }
    }
}

/// Additional exact-status refinement within the active sidebar tab.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum StatusFilter {
    #[default]
    All,
    Downloading,
    Paused,
    Queued,
    Completed,
    Failed,
    Canceled,
}

impl StatusFilter {
    pub const ALL: [Self; 7] = [
        Self::All,
        Self::Downloading,
        Self::Paused,
        Self::Queued,
        Self::Completed,
        Self::Failed,
        Self::Canceled,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Self::All => "All",
            Self::Downloading => "Downloading",
            Self::Paused => "Paused",
            Self::Queued => "Queued",
            Self::Completed => "Completed",
            Self::Failed => "Failed",
            Self::Canceled => "Canceled",
        }
    }

    fn matches(self, row: &DownloadRow) -> bool {
        match self {
            Self::All => true,
            Self::Downloading => row.status == Status::Active,
            Self::Paused => row.status == Status::Paused,
            Self::Queued => row.status == Status::Queued,
            Self::Completed => row.status == Status::Done,
            Self::Failed => matches!(row.status, Status::Error | Status::Expired),
            Self::Canceled => row.status == Status::Canceled,
        }
    }
}

/// Extension-based file-type refinement, independent of daemon categories.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum FileTypeFilter {
    #[default]
    AllTypes,
    Videos,
    PackagesArchives,
    Other,
}

impl FileTypeFilter {
    pub const ALL: [Self; 4] = [
        Self::AllTypes,
        Self::Videos,
        Self::PackagesArchives,
        Self::Other,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Self::AllTypes => "All types",
            Self::Videos => "Videos",
            Self::PackagesArchives => "Packages & Archives",
            Self::Other => "Other",
        }
    }

    fn matches(self, row: &DownloadRow) -> bool {
        match self {
            Self::AllTypes => true,
            Self::Videos => file_class(row.filename()) == FileClass::Video,
            Self::PackagesArchives => file_class(row.filename()) == FileClass::PackageArchive,
            Self::Other => file_class(row.filename()) == FileClass::Other,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum FileClass {
    Video,
    PackageArchive,
    Other,
}

fn file_class(filename: &str) -> FileClass {
    let extension = filename
        .rsplit_once('.')
        .map(|(_, extension)| extension.to_ascii_lowercase())
        .unwrap_or_default();
    match extension.as_str() {
        "mp4" | "mkv" | "webm" | "avi" | "mov" | "m4v" | "mpg" | "mpeg" | "wmv" | "flv" | "3gp"
        | "ts" | "m2ts" => FileClass::Video,
        "apk" | "zip" | "tar" | "iso" | "img" | "7z" | "rar" | "gz" | "tgz" | "bz2" | "xz"
        | "zst" | "exe" | "msi" | "appimage" | "deb" | "rpm" | "dmg" | "pkg" => {
            FileClass::PackageArchive
        }
        _ => FileClass::Other,
    }
}

/// Ordering applied after every active filter has selected the visible rows.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum DownloadSort {
    #[default]
    Default,
    NameAscending,
    NameDescending,
    SizeDescending,
    SizeAscending,
    Status,
}

impl DownloadSort {
    pub const ALL: [Self; 6] = [
        Self::Default,
        Self::NameAscending,
        Self::NameDescending,
        Self::SizeDescending,
        Self::SizeAscending,
        Self::Status,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Self::Default => "Newest first (default)",
            Self::NameAscending => "Name (A → Z)",
            Self::NameDescending => "Name (Z → A)",
            Self::SizeDescending => "Size (Largest first)",
            Self::SizeAscending => "Size (Smallest first)",
            Self::Status => "Status",
        }
    }

    pub fn button_label(self) -> Option<&'static str> {
        match self {
            Self::Default => None,
            Self::NameAscending => Some("Name A–Z"),
            Self::NameDescending => Some("Name Z–A"),
            Self::SizeDescending => Some("Size ↓"),
            Self::SizeAscending => Some("Size ↑"),
            Self::Status => Some("Status"),
        }
    }

    fn sort(self, rows: &mut Vec<&DownloadRow>) {
        use std::cmp::Reverse;

        match self {
            Self::Default => {}
            Self::NameAscending => {
                rows.sort_by_cached_key(|row| row.filename().to_lowercase());
            }
            Self::NameDescending => {
                rows.sort_by_cached_key(|row| Reverse(row.filename().to_lowercase()));
            }
            Self::SizeDescending => {
                rows.sort_by_key(|row| Reverse(row.total_bytes));
            }
            Self::SizeAscending => {
                rows.sort_by_key(|row| row.total_bytes);
            }
            Self::Status => {
                rows.sort_by_key(|row| status_rank(&row.status));
            }
        }
    }
}

fn status_rank(status: &Status) -> u8 {
    match status {
        Status::Active => 0,
        Status::Queued => 1,
        Status::Paused => 2,
        Status::Done => 3,
        Status::Error | Status::Expired => 4,
        Status::Canceled => 5,
        Status::Unknown(_) => 6,
    }
}

/// Collection constraints: sidebar tab, optional refinements, daemon category,
/// and search text. Sorting is owned by [`Model`] and applied afterwards.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct FilterState {
    tab: Tab,
    status: StatusFilter,
    file_type: FileTypeFilter,
    category: Option<u32>,
    search: String,
}

impl FilterState {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn tab(&self) -> Tab {
        self.tab
    }

    pub fn set_tab(&mut self, tab: Tab) {
        self.tab = tab;
    }

    pub fn status(&self) -> StatusFilter {
        self.status
    }

    pub fn set_status(&mut self, status: StatusFilter) {
        self.status = status;
    }

    pub fn file_type(&self) -> FileTypeFilter {
        self.file_type
    }

    pub fn set_file_type(&mut self, file_type: FileTypeFilter) {
        self.file_type = file_type;
    }

    pub fn has_refinements(&self) -> bool {
        self.status != StatusFilter::All || self.file_type != FileTypeFilter::AllTypes
    }

    /// Reset only the section-menu refinements, preserving sidebar and search.
    pub fn reset_refinements(&mut self) {
        self.status = StatusFilter::All;
        self.file_type = FileTypeFilter::AllTypes;
    }

    /// `None` means all categories. Category `0` is the C sentinel for "all",
    /// so it normalizes to `None`.
    pub fn category(&self) -> Option<u32> {
        self.category
    }

    pub fn set_category(&mut self, category: Option<u32>) {
        self.category = category.filter(|id| *id != 0);
    }

    pub fn search(&self) -> &str {
        &self.search
    }

    /// Stores at most [`MAX_SEARCH_CHARS`] characters, matching the C buffer.
    pub fn set_search(&mut self, search: &str) {
        self.search = search.chars().take(MAX_SEARCH_CHARS).collect();
    }

    pub fn clear_search(&mut self) {
        self.search.clear();
    }

    pub fn matches(&self, row: &DownloadRow) -> bool {
        if !self.tab.matches(row) || !self.status.matches(row) || !self.file_type.matches(row) {
            return false;
        }
        if let Some(category) = self.category
            && row.category_id != category
        {
            return false;
        }
        row.matches_search(&self.search)
    }

    pub fn visible<'a>(&self, rows: &'a [DownloadRow]) -> Vec<&'a DownloadRow> {
        rows.iter().filter(|row| self.matches(row)).collect()
    }
}

// ---------------------------------------------------------------------------
// Queues and categories
// ---------------------------------------------------------------------------

/// Port of `Queue` from `src/core/download_record.h`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Queue {
    pub weekdays: u8,
    pub keep_awake: bool,
    pub date: String,
    pub hourly_bytes: i64,
    pub daily_bytes: i64,
    pub id: u32,
    pub name: String,
    pub priority: i32,
    /// `0` means no per-queue limit.
    pub max_concurrent: i32,
    /// `HH:MM`, or empty for "always".
    pub schedule_start: String,
    pub schedule_stop: String,
    pub post_action: String,
    pub post_action_arg: String,
    pub created_at: i64,
}

/// Port of `IpcCategoryV1`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Category {
    pub id: u32,
    pub name: String,
    pub extensions: String,
    pub default_dir: String,
    pub created_at: i64,
}

impl Category {
    pub fn is_custom(&self) -> bool {
        self.id > 1 && !CategoryDraft::reserved_name(&self.name)
    }

    /// Convert a decoded `IpcCategoryV1` row.
    pub fn from_record(record: &crate::ipc::CategoryRecord) -> Self {
        Self {
            id: record.id,
            name: record.name.clone(),
            extensions: record.extensions.clone(),
            default_dir: record.default_dir.clone(),
            created_at: record.created_at,
        }
    }
}

/// Platform default when the daemon has no configured download directory.
pub fn default_download_folder() -> String {
    crate::platform::default_download_directory()
        .to_string_lossy()
        .into_owned()
}

// ---------------------------------------------------------------------------
// Progress events
// ---------------------------------------------------------------------------

/// Port of `IpcProgressV2` (`MSG_STATUS_EVENT_V2`).
#[derive(Clone, Debug, PartialEq)]
pub struct ProgressV2 {
    pub download_id: u32,
    pub bytes_received: u64,
    /// `0` means unknown.
    pub total_bytes: u64,
    pub speed_bps: u64,
    /// [`UNKNOWN_ETA`] means unknown.
    pub eta_seconds: u64,
    pub progress: f32,
    pub status: String,
    pub error: String,
}

impl Default for ProgressV2 {
    fn default() -> Self {
        Self {
            download_id: 0,
            bytes_received: 0,
            total_bytes: 0,
            speed_bps: 0,
            eta_seconds: UNKNOWN_ETA,
            progress: 0.0,
            status: String::new(),
            error: String::new(),
        }
    }
}

/// Decoded `MSG_UPDATE_STATUS_V1` / `MSG_UPDATE_CHECK_V1` JSON.
///
/// The daemon owns all update policy and network access; this is a read-only
/// view for the banner and the Settings → Updates section.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct UpdateStatus {
    pub ok: bool,
    pub checked: bool,
    pub available: bool,
    pub managed: bool,
    pub can_apply: bool,
    pub phase: String,
    pub progress: u8,
    pub error: String,
    pub install_source: String,
    pub update_command: String,
    pub current_version: String,
    pub latest_version: String,
    pub channel: String,
    pub mode: String,
    pub decision: String,
    pub message: String,
    pub notes_url: String,
    pub asset_url: String,
    pub last_check: i64,
}

impl UpdateStatus {
    /// Parse a daemon status object. Returns `None` when the value is not an
    /// object so a malformed event cannot replace the current state.
    pub fn from_json(value: &serde_json::Value) -> Option<Self> {
        let object = value.as_object()?;
        let string = |key: &str| {
            object
                .get(key)
                .and_then(serde_json::Value::as_str)
                .unwrap_or_default()
                .to_string()
        };
        let boolean = |key: &str| {
            object
                .get(key)
                .and_then(serde_json::Value::as_bool)
                .unwrap_or(false)
        };
        Some(Self {
            ok: boolean("ok"),
            checked: boolean("checked"),
            available: boolean("available"),
            managed: boolean("managed"),
            can_apply: boolean("can_apply"),
            phase: string("phase"),
            progress: object
                .get("progress")
                .and_then(serde_json::Value::as_u64)
                .unwrap_or_default()
                .min(100) as u8,
            error: string("error"),
            install_source: string("install_source"),
            update_command: string("update_command"),
            current_version: string("current_version"),
            latest_version: string("latest_version"),
            channel: string("channel"),
            mode: string("mode"),
            decision: string("decision"),
            message: string("message"),
            notes_url: string("notes_url"),
            asset_url: string("asset_url"),
            last_check: object
                .get("last_check")
                .and_then(serde_json::Value::as_i64)
                .unwrap_or(0),
        })
    }

    /// The banner only appears for a concrete, newer release.
    pub fn banner_visible(&self) -> bool {
        self.available && !self.latest_version.is_empty()
    }

    pub fn installing(&self) -> bool {
        matches!(
            self.phase.as_str(),
            "checking" | "downloading" | "verifying" | "applying" | "restarting"
        )
    }

    pub fn phase_label(&self) -> Option<String> {
        match self.phase.as_str() {
            "checking" => Some("Checking the signed feed".into()),
            "downloading" => Some(format!("Downloading update · {}%", self.progress)),
            "verifying" => Some("Verifying update".into()),
            "applying" => Some("Installing update".into()),
            "restarting" => Some("Restarting cdm".into()),
            _ => None,
        }
    }

    /// One-line banner/status sentence.
    pub fn banner_text(&self) -> String {
        if self.latest_version.is_empty() {
            return "No update information yet.".to_string();
        }
        if self.ready_to_install() {
            format!("cdm {} is ready to install.", self.latest_version)
        } else if self.available {
            format!(
                "cdm {} is available (you have {}).",
                self.latest_version, self.current_version
            )
        } else {
            format!("cdm {} is up to date.", self.current_version)
        }
    }

    pub fn ready_to_install(&self) -> bool {
        self.available && self.can_apply && self.phase == "downloaded"
    }
}

/// Format a Unix timestamp as `YYYY-MM-DD HH:MM UTC`; `0` means "never".
///
/// Uses the civil-from-days algorithm so the GUI has no localization or time
/// zone dependency for this single label.
pub fn format_epoch_utc(epoch: i64) -> String {
    if epoch <= 0 {
        return "never".to_string();
    }
    let days = epoch.div_euclid(86_400);
    let seconds = epoch.rem_euclid(86_400);
    let (year, month, day) = civil_from_days(days);
    format!(
        "{:04}-{:02}-{:02} {:02}:{:02} UTC",
        year,
        month,
        day,
        seconds / 3600,
        (seconds / 60) % 60
    )
}

fn civil_from_days(days: i64) -> (i64, i64, i64) {
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let day_of_era = z - era * 146_097;
    let year_of_era =
        (day_of_era - day_of_era / 1460 + day_of_era / 36_524 - day_of_era / 146_096) / 365;
    let year = year_of_era + era * 400;
    let day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
    let mp = (5 * day_of_year + 2) / 153;
    let day = day_of_year - (153 * mp + 2) / 5 + 1;
    let month = if mp < 10 { mp + 3 } else { mp - 9 };
    (if month <= 2 { year + 1 } else { year }, month, day)
}

// ---------------------------------------------------------------------------
// Formatting helpers
// ---------------------------------------------------------------------------

fn schedule_minutes(value: &str) -> Option<u32> {
    let bytes = value.as_bytes();
    if bytes.len() != 5 || bytes[2] != b':' {
        return None;
    }
    if !bytes
        .iter()
        .enumerate()
        .all(|(index, byte)| index == 2 || byte.is_ascii_digit())
    {
        return None;
    }
    let hour = u32::from(bytes[0] - b'0') * 10 + u32::from(bytes[1] - b'0');
    let minute = u32::from(bytes[3] - b'0') * 10 + u32::from(bytes[4] - b'0');
    (hour < 24 && minute < 60).then_some(hour * 60 + minute)
}

/// `gui_schedule_valid()`: both empty, or two valid, different `HH:MM` times.
pub fn schedule_valid(start: &str, stop: &str) -> bool {
    if start.is_empty() && stop.is_empty() {
        return true;
    }
    match (schedule_minutes(start), schedule_minutes(stop)) {
        (Some(start), Some(stop)) => start != stop,
        _ => false,
    }
}

/// `clipboard_url_valid()`: an absolute HTTP(S) URL with a host and no
/// whitespace or control characters.
pub fn is_http_url(text: &str) -> bool {
    let Some(host) = text
        .strip_prefix("https://")
        .or_else(|| text.strip_prefix("http://"))
    else {
        return false;
    };
    if host.is_empty() || host.starts_with('/') || host.starts_with('?') || host.starts_with('#') {
        return false;
    }
    !text
        .chars()
        .any(|character| character.is_whitespace() || character.is_control())
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ManifestKind {
    Hls,
    Dash,
}

pub(crate) fn direct_manifest_kind(url: &str) -> Option<ManifestKind> {
    if !is_http_url(url) {
        return None;
    }
    let (_, rest) = url.split_once("://")?;
    let address = rest.split(['?', '#']).next()?;
    let (_, path) = address.split_once('/')?;
    let (_, extension) = path.rsplit_once('.')?;
    if extension.eq_ignore_ascii_case("m3u8") {
        Some(ManifestKind::Hls)
    } else if extension.eq_ignore_ascii_case("mpd") {
        Some(ManifestKind::Dash)
    } else {
        None
    }
}

/// Preserve the first spelling of each URL. Match the daemon's comparison
/// of scheme, host, default port and fragment while retaining path case.
pub fn parse_mirror_urls(text: &str, primary: &str) -> Result<Vec<String>, DraftError> {
    fn key(url: &str) -> Option<String> {
        let (scheme, rest) = url.split_once("://")?;
        let scheme = scheme.to_ascii_lowercase();
        if !matches!(scheme.as_str(), "http" | "https")
            || url.len() >= crate::ipc::MAX_URL_LEN
            || url.chars().any(|c| c.is_whitespace() || c.is_control())
        {
            return None;
        }
        let end = rest.find(['/', '?', '#']).unwrap_or(rest.len());
        let authority = &rest[..end];
        let (userinfo, host_port) = authority
            .rsplit_once('@')
            .map_or(("", authority), |(user, host)| {
                (&authority[..user.len() + 1], host)
            });
        let host_end = if host_port.starts_with('[') {
            host_port.find(']')? + 1
        } else {
            host_port.find(':').unwrap_or(host_port.len())
        };
        let (host, port) = host_port.split_at(host_end);
        if host.is_empty() || host == "[]" || host.contains('\\') {
            return None;
        }
        let port = if port.is_empty() {
            ""
        } else {
            let value = port.strip_prefix(':')?;
            let number = value.parse::<u16>().ok()?;
            if !value.bytes().all(|b| b.is_ascii_digit()) {
                return None;
            }
            if (scheme == "http" && number == 80) || (scheme == "https" && number == 443) {
                ""
            } else {
                port
            }
        };
        let tail = rest[end..].split('#').next().unwrap_or_default();
        Some(format!(
            "{scheme}://{userinfo}{}{port}{tail}",
            host.to_ascii_lowercase()
        ))
    }

    let mut seen = std::collections::HashSet::new();
    if let Some(primary) = key(primary) {
        seen.insert(primary);
    }
    let mut urls = Vec::new();
    for url in text.lines().map(str::trim).filter(|line| !line.is_empty()) {
        let normalized = key(url).ok_or(DraftError::InvalidMirror)?;
        if seen.insert(normalized) {
            if urls.len() == crate::ipc::MAX_MIRRORS {
                return Err(DraftError::TooManyMirrors);
            }
            urls.push(url.to_owned());
        }
    }
    Ok(urls)
}

/// `parse_number()`: a whole decimal number in `min..=max`. Leading whitespace
/// is accepted (like `strtol`); trailing text is rejected.
fn parse_number(text: &str, min: i64, max: i64) -> Option<i64> {
    let trimmed = text.trim_start();
    if trimmed.is_empty() {
        return None;
    }
    let value = trimmed.parse::<i64>().ok()?;
    (min..=max).contains(&value).then_some(value)
}

// ---------------------------------------------------------------------------
// Dialog drafts
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DraftError {
    MissingUrl,
    MissingFolder,
    InvalidFolder,
    InvalidUrl,
    InvalidChecksum,
    InvalidMirror,
    TooManyMirrors,
    InvalidSpeedLimit(SpeedLimitError),
    MissingName,
    ReservedCategory,
    InvalidPriority,
    InvalidMaxConcurrent,
    InvalidSchedule,
    InvalidQueueDate,
    InvalidQuota,
    PostActionDisabled,
    MissingCommand,
}

impl DraftError {
    pub fn message(self) -> &'static str {
        match self {
            DraftError::MissingUrl => "Enter a URL.",
            DraftError::MissingFolder => "Enter a destination folder.",
            DraftError::InvalidFolder => "Enter a valid destination folder.",
            DraftError::InvalidUrl => "Enter a valid http:// or https:// URL.",
            DraftError::InvalidMirror => "Enter valid HTTP(S) mirror URLs, one per line.",
            DraftError::TooManyMirrors => "Enter up to 8 distinct mirror URLs.",
            DraftError::InvalidChecksum => {
                "Enter a hexadecimal MD5, SHA-1, SHA-256 or SHA-512 checksum."
            }
            DraftError::InvalidSpeedLimit(error) => error.message(),
            DraftError::ReservedCategory => "Choose a name outside the built-in categories.",
            DraftError::MissingName => "A name is required.",
            DraftError::InvalidPriority => "Priority must be between 0 and 1000.",
            DraftError::InvalidMaxConcurrent => {
                "Maximum concurrent downloads must be between 0 and 64."
            }
            DraftError::InvalidQuota => "Enter an amount in MB or GB, or leave the quota blank.",
            DraftError::InvalidQueueDate => "Enter a valid date in YYYY-MM-DD format.",
            DraftError::InvalidSchedule => "Enter two different HH:MM times, or leave both empty.",
            DraftError::PostActionDisabled => {
                "Enable this post action in the configuration before saving."
            }
            DraftError::MissingCommand => "Enter a command to run.",
        }
    }
}

impl fmt::Display for DraftError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.message())
    }
}

impl std::error::Error for DraftError {}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct ManifestSource {
    pub url: String,
    pub options: AddOptions,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum ManifestChoice {
    Probing,
    Selected(MediaSelection),
}

/// Draft for the "new download" modal.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AddDownloadDraft {
    pub url: String,
    pub folder: String,
    pub username: String,
    pub password: String,
    pub negotiated_auth: bool,
    pub cookie: String,
    pub referrer: String,
    pub headers: String,
    pub sha256: String,
    pub mirrors: String,
    pub speed_limit: BandwidthLimit,
    /// `0` selects the default queue.
    pub queue_id: u32,
    pub category_id: u32,
    pub advanced: bool,
    /// Set once the user edits or picks the folder; disables auto-directory.
    pub folder_explicit: bool,
    pub(crate) manifest_choice: Option<(ManifestSource, ManifestChoice)>,
}

impl AddDownloadDraft {
    pub fn new(default_folder: impl Into<String>) -> Self {
        Self {
            url: String::new(),
            folder: default_folder.into(),
            username: String::new(),
            password: String::new(),
            negotiated_auth: false,
            cookie: String::new(),
            referrer: String::new(),
            headers: String::new(),
            sha256: String::new(),
            mirrors: String::new(),
            speed_limit: BandwidthLimit::default(),
            queue_id: 0,
            category_id: 0,
            advanced: false,
            folder_explicit: false,
            manifest_choice: None,
        }
    }

    pub(crate) fn request_context(&self) -> AddOptions {
        let optional = |value: &String| (!value.is_empty()).then(|| value.clone());
        AddOptions {
            auth_user: optional(&self.username),
            auth_password: optional(&self.password),
            negotiated_auth: self.negotiated_auth,
            cookie: optional(&self.cookie),
            referrer: optional(&self.referrer),
            extra_headers: optional(&self.headers),
            ..Default::default()
        }
    }

    pub(crate) fn manifest_source(&self) -> Option<ManifestSource> {
        direct_manifest_kind(&self.url)?;
        self.mirrors.trim().is_empty().then(|| ManifestSource {
            url: self.url.clone(),
            options: self.request_context(),
        })
    }

    pub(crate) fn current_manifest_choice(&self) -> Option<&ManifestChoice> {
        let (source, choice) = self.manifest_choice.as_ref()?;
        (self.manifest_source().as_ref() == Some(source)).then_some(choice)
    }

    /// Returns the parsed speed limit, or the first validation error.
    pub fn validate(&self) -> Result<u64, DraftError> {
        if self.url.is_empty() {
            return Err(DraftError::MissingUrl);
        }
        if !is_http_url(&self.url) {
            return Err(DraftError::InvalidUrl);
        }
        if self.folder.trim().is_empty() {
            return Err(DraftError::MissingFolder);
        }
        if crate::platform::validate_download_path(std::path::Path::new(&self.folder)).is_err() {
            return Err(DraftError::InvalidFolder);
        }
        if !self.sha256.is_empty()
            && (!matches!(self.sha256.len(), 32 | 40 | 64 | 128)
                || !self.sha256.bytes().all(|b| b.is_ascii_hexdigit()))
        {
            return Err(DraftError::InvalidChecksum);
        }
        self.mirror_urls()?;
        self.speed_limit
            .bytes_per_sec()
            .map_err(DraftError::InvalidSpeedLimit)
    }

    pub fn mirror_urls(&self) -> Result<Vec<String>, DraftError> {
        parse_mirror_urls(&self.mirrors, &self.url)
    }

    /// Resets the form after a successful enqueue, matching `draw_add()`.
    pub fn reset(&mut self, default_folder: impl Into<String>) {
        self.url.clear();
        self.username.clear();
        self.password.clear();
        self.negotiated_auth = false;
        self.cookie.clear();
        self.referrer.clear();
        self.headers.clear();
        self.sha256.clear();
        self.mirrors.clear();
        self.folder = default_folder.into();
        self.folder_explicit = false;
        self.category_id = 0;
        self.speed_limit = BandwidthLimit::default();
        self.queue_id = 0;
        self.advanced = false;
        self.manifest_choice = None;
    }
}

impl Default for AddDownloadDraft {
    fn default() -> Self {
        Self::new("")
    }
}

/// Draft for the queue create/edit modal (`queue_fields()`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct QueueDraft {
    pub weekdays: u8,
    pub keep_awake: bool,
    pub date: String,
    pub hourly_quota: String,
    pub daily_quota: String,
    pub id: u32,
    pub name: String,
    pub priority_text: String,
    pub max_concurrent_text: String,
    pub schedule_start: String,
    pub schedule_stop: String,
    pub post_action: String,
    pub post_action_arg: String,
}

impl Default for QueueDraft {
    fn default() -> Self {
        Self {
            id: 0,
            name: String::new(),
            weekdays: 127,
            keep_awake: false,
            date: String::new(),
            hourly_quota: String::new(),
            daily_quota: String::new(),
            priority_text: "0".to_string(),
            max_concurrent_text: "0".to_string(),
            schedule_start: String::new(),
            schedule_stop: String::new(),
            post_action: "none".to_string(),
            post_action_arg: String::new(),
        }
    }
}

fn format_quota(bytes: i64) -> String {
    if bytes == 0 {
        String::new()
    } else if bytes % 1_000_000_000 == 0 {
        format!("{} GB", bytes / 1_000_000_000)
    } else {
        let amount = format!("{}.{:06}", bytes / 1_000_000, bytes % 1_000_000);
        format!("{} MB", amount.trim_end_matches('0').trim_end_matches('.'))
    }
}

fn parse_quota(text: &str) -> Result<i64, DraftError> {
    let text = text.trim();
    if text.is_empty() || text == "0" {
        return Ok(0);
    }
    let (n, unit) = text
        .strip_suffix("MB")
        .map(|n| (n, 1_000_000))
        .or_else(|| text.strip_suffix("GB").map(|n| (n, 1_000_000_000)))
        .ok_or(DraftError::InvalidQuota)?;
    let digits = n.trim_end();
    let (whole, fraction) = digits.split_once('.').unwrap_or((digits, ""));
    let precision = if unit == 1_000_000 { 6 } else { 9 };
    if fraction.len() > precision
        || digits.ends_with('.')
        || !whole
            .bytes()
            .chain(fraction.bytes())
            .all(|b| b.is_ascii_digit())
    {
        return Err(DraftError::InvalidQuota);
    }
    let tail = fraction
        .bytes()
        .fold(0i64, |n, b| n * 10 + i64::from(b - b'0'))
        * 10i64.pow((precision - fraction.len()) as u32);
    whole
        .parse::<i64>()
        .ok()
        .and_then(|n| n.checked_mul(unit))
        .and_then(|n| n.checked_add(tail))
        .ok_or(DraftError::InvalidQuota)
}

fn valid_queue_date(text: &str) -> bool {
    if text.is_empty() {
        return true;
    }
    let b = text.as_bytes();
    if b.len() != 10
        || !b.iter().enumerate().all(|(i, b)| {
            if i == 4 || i == 7 {
                *b == b'-'
            } else {
                b.is_ascii_digit()
            }
        })
    {
        return false;
    }
    let year: u32 = text[..4].parse().unwrap();
    let month: usize = text[5..7].parse().unwrap();
    let day: u32 = text[8..].parse().unwrap();
    let leap = year.is_multiple_of(4) && (!year.is_multiple_of(100) || year.is_multiple_of(400));
    let days = [
        0,
        31,
        28 + u32::from(leap),
        31,
        30,
        31,
        30,
        31,
        31,
        30,
        31,
        30,
        31,
    ];
    year > 0 && day > 0 && days.get(month).is_some_and(|max| day <= *max)
}

impl QueueDraft {
    pub fn from_queue(queue: &Queue) -> Self {
        Self {
            id: queue.id,
            name: queue.name.clone(),
            weekdays: if queue.weekdays == 0 {
                127
            } else {
                queue.weekdays
            },
            keep_awake: queue.keep_awake,
            date: queue.date.clone(),
            hourly_quota: format_quota(queue.hourly_bytes),
            daily_quota: format_quota(queue.daily_bytes),
            priority_text: queue.priority.to_string(),
            max_concurrent_text: queue.max_concurrent.to_string(),
            schedule_start: queue.schedule_start.clone(),
            schedule_stop: queue.schedule_stop.clone(),
            post_action: queue.post_action.clone(),
            post_action_arg: queue.post_action_arg.clone(),
        }
    }

    /// `queue_draft_valid()`. `action_enabled` stands in for
    /// `config_post_action_enabled()`, which belongs to the config layer.
    pub fn validate(&self, action_enabled: impl Fn(&str) -> bool) -> Result<Queue, DraftError> {
        if self.name.is_empty() {
            return Err(DraftError::MissingName);
        }
        let priority =
            parse_number(&self.priority_text, 0, 1000).ok_or(DraftError::InvalidPriority)? as i32;
        let max_concurrent = parse_number(&self.max_concurrent_text, 0, 64)
            .ok_or(DraftError::InvalidMaxConcurrent)? as i32;
        if !schedule_valid(&self.schedule_start, &self.schedule_stop) {
            return Err(DraftError::InvalidSchedule);
        }
        let action = if self.post_action.is_empty() {
            "none"
        } else {
            self.post_action.as_str()
        };
        if action != "none" && !action_enabled(action) {
            return Err(DraftError::PostActionDisabled);
        }
        if action == "command" && self.post_action_arg.is_empty() {
            return Err(DraftError::MissingCommand);
        }
        if !valid_queue_date(&self.date) {
            return Err(DraftError::InvalidQueueDate);
        }
        Ok(Queue {
            weekdays: if self.weekdays == 127 {
                0
            } else {
                self.weekdays
            },
            keep_awake: self.keep_awake,
            date: self.date.clone(),
            hourly_bytes: parse_quota(&self.hourly_quota)?,
            daily_bytes: parse_quota(&self.daily_quota)?,
            id: self.id,
            name: self.name.clone(),
            priority,
            max_concurrent,
            schedule_start: self.schedule_start.clone(),
            schedule_stop: self.schedule_stop.clone(),
            post_action: action.to_string(),
            post_action_arg: self.post_action_arg.clone(),
            created_at: 0,
        })
    }
}

/// Draft for the category create/edit modal.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct CategoryDraft {
    pub id: u32,
    pub name: String,
    pub extensions: String,
    pub default_dir: String,
}

impl CategoryDraft {
    fn reserved_name(name: &str) -> bool {
        name.eq_ignore_ascii_case("General")
            || crate::config::CATEGORY_SETTINGS
                .iter()
                .any(|(label, _)| name.eq_ignore_ascii_case(label))
    }

    pub fn from_category(category: &Category) -> Self {
        Self {
            id: category.id,
            name: category.name.clone(),
            extensions: category.extensions.clone(),
            default_dir: category.default_dir.clone(),
        }
    }

    pub fn validate(&self) -> Result<Category, DraftError> {
        if self.name.is_empty() {
            return Err(DraftError::MissingName);
        }
        if Self::reserved_name(&self.name) {
            return Err(DraftError::ReservedCategory);
        }
        if self.default_dir.ends_with('.')
            || self
                .default_dir
                .contains(['/', '\\', ':', '<', '>', '|', '"', '?', '*'])
        {
            return Err(DraftError::InvalidFolder);
        }
        Ok(Category {
            id: self.id,
            name: self.name.clone(),
            extensions: self.extensions.clone(),
            default_dir: self.default_dir.clone(),
            created_at: 0,
        })
    }
}

/// Which modal (if any) is open.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Dialog {
    AddDownload,
    BatchAdd,
    Settings,
    Details,
    QueueAdd,
    QueueEdit,
    QueueDelete,
    CategoryEdit,
    CategoryDelete,
    DeleteConfirm,
}

/// All modal state and in-progress drafts (`UiState` dialog fields).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DialogState {
    pub(crate) job_speed: BandwidthLimit,
    pub active: Option<Dialog>,
    pub add: AddDownloadDraft,
    pub queue: QueueDraft,
    pub category: CategoryDraft,
    pub details_id: Option<u32>,
    pub delete_confirm_path: String,
}

impl DialogState {
    pub fn open(&mut self, dialog: Dialog) {
        self.active = Some(dialog);
    }

    pub fn close(&mut self) {
        self.active = None;
    }

    pub fn is_open(&self, dialog: Dialog) -> bool {
        self.active == Some(dialog)
    }

    /// Opens the details modal and remembers which download to fetch.
    pub fn open_details(&mut self, id: u32) {
        self.details_id = Some(id);
        self.active = Some(Dialog::Details);
    }

    /// Opens the queue modal, prefilled when editing an existing queue.
    pub fn open_queue_edit(&mut self, queue: Option<&Queue>) {
        self.queue = queue.map(QueueDraft::from_queue).unwrap_or_default();
        self.active = Some(if queue.is_some() {
            Dialog::QueueEdit
        } else {
            Dialog::QueueAdd
        });
    }

    /// Opens the category modal, prefilled when editing an existing category.
    pub fn open_category_edit(&mut self, category: Option<&Category>) {
        self.category = category
            .map(CategoryDraft::from_category)
            .unwrap_or_default();
        self.active = Some(Dialog::CategoryEdit);
    }
}

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------

/// The complete client-side UI model.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Model {
    pending_removals: HashSet<u32>,
    removing: HashSet<u32>,
    removal_generation: u64,
    rows: Vec<DownloadRow>,
    queues: Vec<Queue>,
    categories: Vec<Category>,
    pub filter: FilterState,
    sort: DownloadSort,
    pub dialogs: DialogState,
    selected: HashSet<u32>,
    anchor: Option<u32>,
}

impl Model {
    pub fn new() -> Self {
        Self::default()
    }

    /// `gui_model_init()`: clears rows, queues, categories, and selection.
    pub fn clear(&mut self) {
        self.rows.clear();
        self.undo_removals();
        self.removing.clear();
        self.queues.clear();
        self.categories.clear();
        self.select(None);
    }

    pub fn rows(&self) -> &[DownloadRow] {
        &self.rows
    }

    pub fn queues(&self) -> &[Queue] {
        &self.queues
    }

    pub fn categories(&self) -> &[Category] {
        &self.categories
    }

    pub fn selected_id(&self) -> Option<u32> {
        self.selected
            .iter()
            .next()
            .copied()
            .filter(|_| self.selected.len() == 1)
    }

    pub fn select(&mut self, id: Option<u32>) {
        self.anchor = id.filter(|id| *id != 0);
        self.selected = self.anchor.into_iter().collect();
    }

    pub fn is_selected(&self, id: u32) -> bool {
        self.selected.contains(&id)
    }

    pub fn selected_rows(&self) -> impl Iterator<Item = &DownloadRow> {
        self.rows
            .iter()
            .filter(|row| self.is_selected(row.id) && self.filter.matches(row))
    }

    pub fn toggle_selection(&mut self, id: u32) {
        if !self.selected.remove(&id) {
            self.selected.insert(id);
        }
        self.anchor = Some(id);
    }

    pub fn select_visible(&mut self) {
        self.selected = self
            .rows
            .iter()
            .filter(|row| self.filter.matches(row) && !self.removal_hidden(row.id))
            .map(|row| row.id)
            .collect();
        if self.anchor.is_none_or(|id| !self.selected.contains(&id)) {
            self.anchor = self.visible_rows().first().map(|row| row.id);
        }
    }

    pub fn select_range(&mut self, id: u32, cursor: Option<u32>) -> Option<usize> {
        let rows = self.visible_rows();
        let end = rows.iter().position(|row| row.id == id)?;
        let start = self
            .anchor
            .or(cursor)
            .and_then(|anchor| rows.iter().position(|row| row.id == anchor))
            .unwrap_or(end);
        let anchor = rows[start].id;
        self.selected = rows[start.min(end)..=start.max(end)]
            .iter()
            .map(|row| row.id)
            .collect();
        self.anchor = Some(anchor);
        Some(end)
    }

    pub fn row(&self, id: u32) -> Option<&DownloadRow> {
        self.rows.iter().find(|row| row.id == id)
    }

    pub fn row_mut(&mut self, id: u32) -> Option<&mut DownloadRow> {
        self.rows.iter_mut().find(|row| row.id == id)
    }

    pub fn queue(&self, id: u32) -> Option<&Queue> {
        self.queues.iter().find(|queue| queue.id == id)
    }

    pub fn category(&self, id: u32) -> Option<&Category> {
        self.categories.iter().find(|category| category.id == id)
    }

    pub fn sort(&self) -> DownloadSort {
        self.sort
    }

    pub fn set_sort(&mut self, sort: DownloadSort) {
        self.sort = sort;
    }

    pub fn defer_removals(&mut self, ids: &[u32]) -> u64 {
        self.pending_removals.extend(ids.iter().copied());
        self.selected
            .retain(|id| !self.pending_removals.contains(id));
        self.anchor = self.anchor.filter(|id| !self.pending_removals.contains(id));
        self.removal_generation += 1;
        self.removal_generation
    }

    pub fn pending_removal_count(&self) -> usize {
        self.pending_removals.len()
    }

    pub fn undo_removals(&mut self) {
        self.pending_removals.clear();
    }

    pub fn take_removals(&mut self, generation: u64) -> Vec<u32> {
        if self.removal_generation == generation {
            let ids: Vec<_> = self.pending_removals.drain().collect();
            self.removing.extend(ids.iter().copied());
            ids
        } else {
            Vec::new()
        }
    }

    pub fn removal_failed(&mut self, id: u32) {
        self.removing.remove(&id);
    }

    fn removal_hidden(&self, id: u32) -> bool {
        self.pending_removals.contains(&id) || self.removing.contains(&id)
    }

    pub fn visible_rows(&self) -> Vec<&DownloadRow> {
        let mut rows = self.filter.visible(&self.rows);
        rows.retain(|row| !self.removal_hidden(row.id));
        self.sort.sort(&mut rows);
        rows
    }

    pub fn visible_count(&self) -> usize {
        self.rows
            .iter()
            .filter(|row| self.filter.matches(row) && !self.removal_hidden(row.id))
            .count()
    }

    pub fn visible_active_count(&self) -> usize {
        self.rows
            .iter()
            .filter(|row| {
                row.status == Status::Active
                    && self.filter.matches(row)
                    && !self.removal_hidden(row.id)
            })
            .count()
    }

    /// Clears the selection when the selected row is no longer visible.
    /// Mirrors the `find_row(visible, ...)` check in the C render loop.
    pub fn sync_selection(&mut self) {
        if self.selected.is_empty() && self.anchor.is_none() {
            return;
        }
        let visible: HashSet<_> = self
            .rows
            .iter()
            .filter(|row| self.filter.matches(row) && !self.removal_hidden(row.id))
            .map(|row| row.id)
            .collect();
        self.selected.retain(|id| visible.contains(id));
        self.anchor = self.anchor.filter(|id| visible.contains(id));
    }

    /// Replaces the list with a daemon snapshot, preserving newer v2 metrics
    /// for rows that survived by ID.
    ///
    /// Only the identity, URL, destination, category, status, and progress of
    /// each incoming row are used; v2 fields on the input are ignored.
    pub fn apply_snapshot<I>(&mut self, records: I)
    where
        I: IntoIterator<Item = DownloadRow>,
    {
        let previous: std::collections::HashMap<_, _> = self
            .rows
            .drain(..)
            .filter(|row| row.has_v2)
            .map(|row| (row.id, row))
            .collect();
        let mut next = Vec::new();
        for mut incoming in records {
            if incoming.has_v2 {
                incoming.total_bytes = 0;
            }
            incoming.has_v2 = false;
            incoming.bytes_received = if incoming.status == Status::Done {
                incoming.total_bytes
            } else {
                0
            };
            incoming.speed_bps = 0;
            incoming.eta_seconds = 0;
            if !matches!(incoming.status, Status::Error | Status::Expired) {
                incoming.error.clear();
            }
            if let Some(saved) = previous.get(&incoming.id) {
                incoming.has_v2 = true;
                incoming.bytes_received = saved.bytes_received;
                if incoming.total_bytes == 0 || incoming.status != Status::Done {
                    incoming.total_bytes = incoming.total_bytes.max(saved.total_bytes);
                }
                incoming.speed_bps = saved.speed_bps;
                incoming.eta_seconds = saved.eta_seconds;
                if incoming.error.is_empty() && incoming.status == saved.status {
                    incoming.error.clone_from(&saved.error);
                }
                if incoming.status == saved.status {
                    incoming.progress = saved.progress;
                }
            }
            next.push(incoming);
        }
        self.rows = next;
        self.sync_selection();
    }

    /// `gui_model_apply_status_update()` (v1): replaces metrics with zeroes
    /// and clears the error. An empty status keeps the current one.
    pub fn apply_status_update(&mut self, id: u32, status: Option<&str>, progress: f32) {
        let Some(row) = self.row_mut(id) else {
            return;
        };
        row.progress = progress;
        row.has_v2 = false;
        row.bytes_received = 0;
        row.total_bytes = 0;
        row.speed_bps = 0;
        row.eta_seconds = UNKNOWN_ETA;
        row.error.clear();
        if let Some(status) = status.filter(|value| !value.is_empty()) {
            row.status = Status::parse(status);
        }
    }

    /// `gui_model_apply_status_update_v2()`: stores byte metrics and the
    /// optional status update.
    pub fn apply_progress_v2(&mut self, progress: &ProgressV2) {
        let Some(row) = self.row_mut(progress.download_id) else {
            return;
        };
        row.progress = progress.progress;
        if !progress.status.is_empty() {
            row.status = Status::parse(&progress.status);
        }
        row.has_v2 = true;
        row.bytes_received = progress.bytes_received;
        row.total_bytes = progress.total_bytes;
        row.speed_bps = progress.speed_bps;
        row.eta_seconds = progress.eta_seconds;
        row.error = progress.error.clone();
    }

    /// `gui_model_apply_optimistic()`: changes only the status so the row
    /// reacts before the daemon's next event.
    pub fn apply_optimistic(&mut self, id: u32, status: Status) {
        if let Some(row) = self.row_mut(id) {
            row.status = status;
        }
    }

    /// Insert a just-queued download at the front of the snapshot.
    pub fn add_local_row(&mut self, id: u32, url: impl Into<String>, dest_path: impl Into<String>) {
        let row = DownloadRow::new(id, 0, url, dest_path, Status::Queued, 0.0);
        self.rows.insert(0, row);
    }

    /// Removes the first row with `id` (`gui_model_remove_local_row`).
    pub fn remove_row(&mut self, id: u32) {
        self.removing.remove(&id);
        self.pending_removals.remove(&id);
        if let Some(index) = self.rows.iter().position(|row| row.id == id) {
            self.rows.remove(index);
        }
        self.selected.remove(&id);
        self.anchor = self.anchor.filter(|anchor| *anchor != id);
    }

    /// Retain the draft assignment across refreshes while its queue exists.
    pub fn apply_queues(&mut self, queues: Vec<Queue>) {
        if !queues.iter().any(|q| q.id == self.dialogs.add.queue_id) {
            self.dialogs.add.queue_id = 0;
        }
        self.queues = queues;
    }

    /// Replaces the category list. Like `gui_model_apply_categories()`, an
    /// oversized list is rejected and the previous list is kept.
    pub fn apply_categories(&mut self, categories: Vec<Category>) {
        if categories.len() > MAX_CATEGORIES {
            return;
        }
        self.categories = categories;
        // A filter pointing at a deleted category would hide every row.
        if let Some(selected) = self.filter.category()
            && !self
                .categories
                .iter()
                .any(|category| category.id == selected)
        {
            self.filter.set_category(None);
        }
    }

    pub fn apply_category_assignment(&mut self, category: u32, ids: &[u32]) {
        let selected: HashSet<_> = ids.iter().copied().collect();
        for row in &mut self.rows {
            if selected.contains(&row.id) {
                row.category_id = category;
            }
        }
    }

    /// Number of rows in a category, used by the category menu.
    pub fn count_in_category(&self, category_id: u32) -> usize {
        self.rows
            .iter()
            .filter(|row| row.category_id == category_id)
            .count()
    }

    /// Replaces every row without the snapshot merge. This is for initial
    /// mock/preview data; live daemon snapshots go through
    /// [`Model::apply_snapshot`] so in-flight v2 metrics survive.
    pub fn set_rows(&mut self, rows: Vec<DownloadRow>) {
        self.rows = rows;
    }
}

// ---------------------------------------------------------------------------
// App model and mock data
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct StorageUsage {
    total: u64,
    used: u64,
    available: u64,
}

impl StorageUsage {
    pub(crate) fn new(total: u64, used: u64, available: u64) -> Self {
        Self {
            total,
            used,
            available,
        }
    }

    pub(crate) fn total(self) -> u64 {
        self.total
    }
    pub(crate) fn used(self) -> u64 {
        self.used
    }
    pub(crate) fn available(self) -> u64 {
        self.available
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct StorageVolume {
    mount_point: String,
    source: String,
    usage: StorageUsage,
}

impl StorageVolume {
    pub(crate) fn new(mount_point: String, source: String, usage: StorageUsage) -> Self {
        Self {
            mount_point,
            source,
            usage,
        }
    }

    pub(crate) fn mount_point(&self) -> &str {
        &self.mount_point
    }
    pub(crate) fn source(&self) -> &str {
        &self.source
    }
    pub(crate) fn usage(&self) -> StorageUsage {
        self.usage
    }
}

/// The root client-side state used by the GPUI window.
#[derive(Clone, Debug, PartialEq)]
pub struct AppModel {
    pub downloads: Model,
    pub connected: bool,
    pub(crate) storage: Option<Vec<StorageVolume>>,
    pub default_folder: String,
    /// Daemon-owned update status; `None` until the first successful query.
    pub update: Option<UpdateStatus>,
}

impl Default for AppModel {
    fn default() -> Self {
        Self {
            downloads: Model::new(),
            connected: false,
            storage: None,
            default_folder: String::new(),
            update: None,
        }
    }
}

impl AppModel {
    /// Representative data for the first UI pass: five categories and ten
    /// downloads covering every status and the v2 metrics shown in the mockup.
    pub fn mock() -> Self {
        let categories = vec![
            mock_category(1, "Documents", "pdf,doc,docx,txt,md"),
            mock_category(2, "Compressed", "zip,7z,rar,tar,gz"),
            mock_category(3, "Music", "mp3,ogg,flac,wav"),
            mock_category(4, "Video", "mp4,mkv,avi,mov"),
            mock_category(5, "Programs", "exe,appimage,msi,deb,rpm"),
        ];

        let rows = vec![
            mock_row(
                1,
                2,
                "eu.darken.sdmse-v2.1.0-rc0-20100000-FOSS-RELEASE.zip",
                Status::Done,
                1.0,
                100_000_000,
                100_000_000,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                2,
                4,
                "Neural Networks From Scratch - P.1 Intro.mp4",
                Status::Active,
                0.64,
                54_500_000,
                85_200_000,
                3_400_000,
                9,
            ),
            mock_row(
                3,
                5,
                "manjaro_v20.02_xfce_rpi4_2020.02.23-berryboot.img.gz",
                Status::Paused,
                0.14,
                164_400_000,
                1_130_100_000,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                4,
                1,
                "Spring-Professional-Certification-Study-Guide.pdf",
                Status::Done,
                1.0,
                8_400_000,
                8_400_000,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                5,
                5,
                "figma-0.6.2-linux2.AppImage",
                Status::Error,
                0.0,
                0,
                0,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                6,
                2,
                "v4.13.3.zip",
                Status::Done,
                1.0,
                2_100_000,
                2_100_000,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                7,
                3,
                "Ambient Mix 2026.mp3",
                Status::Queued,
                0.0,
                0,
                42_000_000,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                8,
                1,
                "Q4-Report.docx",
                Status::Done,
                1.0,
                1_250_000,
                1_250_000,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                9,
                4,
                "Documentary.2160p.mkv",
                Status::Paused,
                0.31,
                740_000_000,
                2_400_000_000,
                0,
                UNKNOWN_ETA,
            ),
            mock_row(
                10,
                3,
                "Podcast Episode 42.ogg",
                Status::Done,
                1.0,
                18_700_000,
                18_700_000,
                0,
                UNKNOWN_ETA,
            ),
        ];

        let mut downloads = Model::new();
        downloads.apply_categories(categories);
        downloads.set_rows(rows);
        if let Some(error) = downloads.row_mut(5) {
            error.error = "connection reset".to_string();
        }

        Self {
            downloads,
            connected: true,
            storage: Some(vec![
                StorageVolume::new(
                    "/".into(),
                    "/dev/nvme0n1p2".into(),
                    StorageUsage::new(256 << 30, 112 << 30, 128 << 30),
                ),
                StorageVolume::new(
                    "/home".into(),
                    "/dev/nvme0n1p3".into(),
                    StorageUsage::new(512 << 30, 224 << 30, 256 << 30),
                ),
            ]),
            default_folder: "/home/walarch/Downloads".to_string(),
            update: None,
        }
    }

    pub fn total_count(&self) -> usize {
        self.downloads.rows().len()
    }

    pub fn visible_downloads(&self) -> Vec<&DownloadRow> {
        self.downloads.visible_rows()
    }

    pub fn visible_count(&self) -> usize {
        self.downloads.visible_count()
    }

    pub fn visible_active_count(&self) -> usize {
        self.downloads.visible_active_count()
    }

    /// Number of rows currently transferring. Paused, queued, and finished
    /// rows are deliberately excluded so the status bar reports real activity.
    pub fn active_count(&self) -> usize {
        self.downloads
            .rows()
            .iter()
            .filter(|row| row.status == Status::Active)
            .count()
    }

    pub fn selected_row(&self) -> Option<&DownloadRow> {
        self.downloads
            .selected_id()
            .and_then(|id| self.downloads.row(id))
    }

    /// Count for a category, or the total when `category` is `None`.
    pub fn category_count(&self, category: Option<u32>) -> usize {
        match category {
            None => self.total_count(),
            Some(id) => self.downloads.count_in_category(id),
        }
    }

    /// Count of rows matching a toolbar tab, ignoring category and search.
    pub fn tab_count(&self, tab: Tab) -> usize {
        self.downloads
            .rows()
            .iter()
            .filter(|row| tab.matches(row))
            .count()
    }
}

fn mock_category(id: u32, name: &str, extensions: &str) -> Category {
    Category {
        id,
        name: name.to_string(),
        extensions: extensions.to_string(),
        ..Category::default()
    }
}

#[allow(clippy::too_many_arguments)]
fn mock_row(
    id: u32,
    category_id: u32,
    name: &str,
    status: Status,
    progress: f32,
    bytes_received: u64,
    total_bytes: u64,
    speed_bps: u64,
    eta_seconds: u64,
) -> DownloadRow {
    let mut row = DownloadRow::new(
        id,
        category_id,
        format!("https://example.com/{name}"),
        format!("/home/walarch/Downloads/{name}"),
        status,
        progress,
    );
    row.has_v2 = total_bytes > 0;
    row.bytes_received = bytes_received;
    row.total_bytes = total_bytes;
    row.speed_bps = speed_bps;
    row.eta_seconds = eta_seconds;
    row
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn removal_grace_period_survives_snapshots_and_undo() {
        let mut model = Model::new();
        model.set_rows(vec![
            row(1, Status::Done, "one"),
            row(2, Status::Done, "two"),
        ]);
        let first = model.defer_removals(&[1]);
        model.apply_snapshot(model.rows().to_vec());
        assert_eq!(model.visible_rows().len(), 1);
        let second = model.defer_removals(&[2]);
        assert!(model.take_removals(first).is_empty());
        model.undo_removals();
        assert!(model.take_removals(second).is_empty());
        assert_eq!(model.visible_rows().len(), 2);
        let third = model.defer_removals(&[2]);
        assert_eq!(model.take_removals(third), vec![2]);
        assert_eq!(model.visible_rows().len(), 1);
        model.removal_failed(2);
        assert_eq!(model.visible_rows().len(), 2);
    }

    fn row(id: u32, status: Status, name: &str) -> DownloadRow {
        DownloadRow::new(
            id,
            0,
            format!("https://example.com/{name}"),
            format!("/downloads/{name}"),
            status,
            0.5,
        )
    }

    fn row_in_category(id: u32, category: u32, name: &str) -> DownloadRow {
        let mut row = row(id, Status::Queued, name);
        row.category_id = category;
        row
    }

    // -- Status -------------------------------------------------------------

    #[test]
    fn status_parsing_is_canonical_and_case_insensitive() {
        assert_eq!(Status::parse("ACTIVE"), Status::Active);
        assert_eq!(Status::parse("active"), Status::Active);
        assert_eq!(Status::parse("Queued"), Status::Queued);
        assert_eq!(Status::parse("DONE"), Status::Done);
        assert_eq!(Status::parse("ERROR"), Status::Error);
        assert_eq!(Status::parse("CANCELED"), Status::Canceled);
        assert_eq!(Status::parse("PAUSED"), Status::Paused);
        assert_eq!(
            Status::parse("VERIFYING"),
            Status::Unknown("VERIFYING".to_string())
        );
        assert_eq!(Status::Unknown("X".into()).as_str(), "X");
        assert_eq!(Status::Active.to_string(), "ACTIVE");
    }

    #[test]
    fn only_active_and_queued_rows_can_pause() {
        assert!(Status::Active.can_pause());
        assert!(Status::Queued.can_pause());
        assert!(!Status::Paused.can_pause());
        assert!(!Status::Done.can_pause());
        assert!(!Status::Error.can_pause());
        assert!(!Status::Canceled.can_pause());
    }

    // -- Row helpers --------------------------------------------------------

    #[test]
    fn filename_uses_destination_then_url() {
        let mut download = row(1, Status::Active, "movie.mkv");
        assert_eq!(download.filename(), "movie.mkv");
        download.dest_path.clear();
        assert_eq!(download.filename(), "movie.mkv");
        download.url = "https://example.com/a/b/".to_string();
        assert_eq!(download.filename(), "");
        download.url = "https://example.com".to_string();
        assert_eq!(download.filename(), "example.com");
    }

    #[test]
    fn row_converts_from_an_ipc_record() {
        let record = crate::ipc::DownloadRecord {
            id: 9,
            url: "https://example.com/file.bin".to_string(),
            dest_path: "/tmp/file.bin".to_string(),
            status: "active".to_string(),
            progress: 0.75,
            total_size: Some(4096),
            category_id: 0,
            error: String::new(),
        };
        let row = DownloadRow::from_record(&record, 3);
        assert_eq!(row.id, 9);
        assert_eq!(row.category_id, 3);
        assert_eq!(row.status, Status::Active);
        assert_eq!(row.progress, 0.75);
        assert_eq!(row.filename(), "file.bin");
        assert!(!row.has_v2);
    }

    #[test]
    fn search_matches_filename_and_path_case_insensitively() {
        let mut download = row(1, Status::Active, "Movie.MKV");
        assert!(download.matches_search("movie"));
        assert!(download.matches_search("MOVIE.MKV"));
        assert!(download.matches_search("downloads"));
        assert!(download.matches_search(""));
        assert!(!download.matches_search("song"));
        download.dest_path = "/media/Archive/Movie.MKV".to_string();
        assert!(download.matches_search("archive"));
    }

    // -- Filtering ----------------------------------------------------------

    #[test]
    fn all_tab_shows_every_status() {
        let rows = vec![
            row(1, Status::Active, "a"),
            row(2, Status::Paused, "b"),
            row(3, Status::Done, "c"),
            row(4, Status::Error, "d"),
        ];
        let filter = FilterState::new();
        assert_eq!(filter.visible(&rows).len(), 4);
    }

    #[test]
    fn downloading_tab_matches_active_queued_and_paused() {
        let rows = vec![
            row(1, Status::Active, "a"),
            row(2, Status::Queued, "b"),
            row(3, Status::Paused, "c"),
            row(4, Status::Done, "d"),
            row(5, Status::Error, "e"),
            row(6, Status::Canceled, "f"),
        ];
        let mut filter = FilterState::new();
        filter.set_tab(Tab::Downloading);
        let ids: Vec<u32> = filter.visible(&rows).iter().map(|row| row.id).collect();
        assert_eq!(ids, vec![1, 2, 3]);
    }

    #[test]
    fn completed_tab_matches_only_done() {
        let rows = vec![
            row(1, Status::Active, "a"),
            row(2, Status::Done, "b"),
            row(3, Status::Error, "c"),
        ];
        let mut filter = FilterState::new();
        filter.set_tab(Tab::Completed);
        let ids: Vec<u32> = filter.visible(&rows).iter().map(|row| row.id).collect();
        assert_eq!(ids, vec![2]);
    }

    #[test]
    fn queues_tab_does_not_filter_rows() {
        let rows = vec![row(1, Status::Done, "a"), row(2, Status::Active, "b")];
        let mut filter = FilterState::new();
        filter.set_tab(Tab::Queues);
        assert_eq!(filter.visible(&rows).len(), 2);
    }

    #[test]
    fn category_filter_selects_one_category_and_zero_means_all() {
        let rows = vec![
            row_in_category(1, 1, "a"),
            row_in_category(2, 2, "b"),
            row_in_category(3, 1, "c"),
        ];
        let mut filter = FilterState::new();
        filter.set_category(Some(1));
        assert_eq!(filter.category(), Some(1));
        let ids: Vec<u32> = filter.visible(&rows).iter().map(|row| row.id).collect();
        assert_eq!(ids, vec![1, 3]);

        filter.set_category(Some(0));
        assert_eq!(filter.category(), None);
        assert_eq!(filter.visible(&rows).len(), 3);
    }

    #[test]
    fn filters_combine_tab_category_and_search() {
        let mut active = row_in_category(1, 7, "Report.pdf");
        active.status = Status::Active;
        let mut done = row_in_category(2, 7, "Report.pdf");
        done.status = Status::Done;
        let mut other_category = row_in_category(3, 8, "Report.pdf");
        other_category.status = Status::Active;
        let rows = vec![active, done, other_category];

        let mut filter = FilterState::new();
        filter.set_tab(Tab::Downloading);
        filter.set_category(Some(7));
        filter.set_search("report");
        filter.set_status(StatusFilter::Downloading);
        filter.set_file_type(FileTypeFilter::Other);
        assert!(filter.has_refinements());
        let ids: Vec<u32> = filter.visible(&rows).iter().map(|row| row.id).collect();
        assert_eq!(ids, vec![1]);

        filter.set_file_type(FileTypeFilter::Videos);
        assert!(filter.visible(&rows).is_empty());
        filter.reset_refinements();
        assert!(!filter.has_refinements());
        assert_eq!(filter.tab(), Tab::Downloading);
        assert_eq!(filter.search(), "report");
        let ids: Vec<u32> = filter.visible(&rows).iter().map(|row| row.id).collect();
        assert_eq!(ids, vec![1]);
    }

    #[test]
    fn status_refinements_match_each_exact_status() {
        let rows = vec![
            row(1, Status::Active, "active"),
            row(2, Status::Paused, "paused"),
            row(3, Status::Queued, "queued"),
            row(4, Status::Done, "done"),
            row(5, Status::Error, "error"),
            row(6, Status::Canceled, "canceled"),
        ];
        let mut filter = FilterState::new();
        for (status, expected_id) in [
            (StatusFilter::Downloading, 1),
            (StatusFilter::Paused, 2),
            (StatusFilter::Queued, 3),
            (StatusFilter::Completed, 4),
            (StatusFilter::Failed, 5),
            (StatusFilter::Canceled, 6),
        ] {
            filter.set_status(status);
            let ids: Vec<u32> = filter.visible(&rows).iter().map(|row| row.id).collect();
            assert_eq!(ids, vec![expected_id], "{}", status.label());
        }
        filter.set_status(StatusFilter::All);
        assert_eq!(filter.visible(&rows).len(), rows.len());
    }

    #[test]
    fn file_type_refinements_cover_videos_packages_and_other() {
        let rows = vec![
            row(1, Status::Done, "movie.MP4"),
            row(2, Status::Done, "clip.webm"),
            row(3, Status::Done, "installer.apk"),
            row(4, Status::Done, "archive.zip"),
            row(5, Status::Done, "image.iso"),
            row(6, Status::Done, "installer.AppImage"),
            row(7, Status::Done, "backup.tar"),
            row(8, Status::Done, "music.mp3"),
            row(9, Status::Done, "document.pdf"),
            row(10, Status::Done, "README"),
        ];
        let mut filter = FilterState::new();
        for (file_type, expected) in [
            (FileTypeFilter::Videos, vec![1, 2]),
            (FileTypeFilter::PackagesArchives, vec![3, 4, 5, 6, 7]),
            (FileTypeFilter::Other, vec![8, 9, 10]),
        ] {
            filter.set_file_type(file_type);
            let ids: Vec<u32> = filter.visible(&rows).iter().map(|row| row.id).collect();
            assert_eq!(ids, expected, "{}", file_type.label());
        }
        filter.set_file_type(FileTypeFilter::AllTypes);
        assert_eq!(filter.visible(&rows).len(), rows.len());
    }

    #[test]
    fn search_is_capped_at_the_c_buffer_size() {
        let mut filter = FilterState::new();
        let long = "x".repeat(MAX_SEARCH_CHARS + 50);
        filter.set_search(&long);
        assert_eq!(filter.search().chars().count(), MAX_SEARCH_CHARS);
        filter.clear_search();
        assert!(filter.search().is_empty());
    }

    // -- Sorting ------------------------------------------------------------

    fn sorting_rows() -> Vec<DownloadRow> {
        let mut rows = vec![
            row(1, Status::Active, "beta.mp4"),
            row(2, Status::Done, "Alpha.zip"),
            row(3, Status::Paused, "alpha.mkv"),
            row(4, Status::Queued, "Gamma.pdf"),
        ];
        for (row, size) in rows.iter_mut().zip([100, 300, 200, 0]) {
            row.total_bytes = size;
        }
        rows
    }

    fn visible_ids(model: &Model) -> Vec<u32> {
        model.visible_rows().iter().map(|row| row.id).collect()
    }

    #[test]
    fn default_name_and_size_sorts_are_deterministic() {
        let mut model = Model::new();
        model.set_rows(sorting_rows());
        assert_eq!(visible_ids(&model), vec![1, 2, 3, 4]);

        for (sort, expected) in [
            (DownloadSort::NameAscending, vec![3, 2, 1, 4]),
            (DownloadSort::NameDescending, vec![4, 1, 2, 3]),
            (DownloadSort::SizeDescending, vec![2, 3, 1, 4]),
            (DownloadSort::SizeAscending, vec![4, 1, 3, 2]),
        ] {
            model.set_sort(sort);
            assert_eq!(visible_ids(&model), expected, "{}", sort.label());
        }

        model.set_sort(DownloadSort::Default);
        assert_eq!(visible_ids(&model), vec![1, 2, 3, 4]);
    }

    #[test]
    fn status_sort_groups_rows_in_workflow_order() {
        let mut model = Model::new();
        model.set_rows(vec![
            row(1, Status::Unknown("VERIFYING".to_string()), "unknown"),
            row(2, Status::Canceled, "canceled"),
            row(3, Status::Error, "failed"),
            row(4, Status::Done, "done"),
            row(5, Status::Paused, "paused"),
            row(6, Status::Queued, "queued"),
            row(7, Status::Active, "beta"),
            row(8, Status::Active, "alpha"),
        ]);
        model.set_sort(DownloadSort::Status);
        assert_eq!(visible_ids(&model), vec![7, 8, 6, 5, 4, 3, 2, 1]);
    }

    #[test]
    fn filtering_precedes_sorting_and_drives_visible_counts() {
        let mut model = Model::new();
        model.set_rows(sorting_rows());
        model.filter.set_file_type(FileTypeFilter::Videos);
        model.set_sort(DownloadSort::NameAscending);

        assert_eq!(visible_ids(&model), vec![3, 1]);
        assert_eq!(model.visible_count(), 2);
        assert_eq!(model.visible_active_count(), 1);

        model.filter.set_status(StatusFilter::Paused);
        assert_eq!(visible_ids(&model), vec![3]);
        assert_eq!(model.visible_count(), 1);
        assert_eq!(model.visible_active_count(), 0);
    }

    // -- Snapshot merge -----------------------------------------------------

    #[test]
    fn snapshot_replaces_rows_and_drops_missing_ids() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a"), row(2, Status::Done, "b")]);
        assert_eq!(model.rows().len(), 2);
        model.apply_snapshot(vec![row(2, Status::Done, "b")]);
        assert_eq!(model.rows().len(), 1);
        assert_eq!(model.rows()[0].id, 2);
    }

    #[test]
    fn snapshot_preserves_v2_metrics_when_status_is_unchanged() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_progress_v2(&ProgressV2 {
            download_id: 1,
            bytes_received: 512,
            total_bytes: 1024,
            speed_bps: 64,
            eta_seconds: 8,
            progress: 0.5,
            status: "ACTIVE".to_string(),
            error: "warning".to_string(),
        });

        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        let merged = model.row(1).unwrap();
        assert!(merged.has_v2);
        assert_eq!(merged.bytes_received, 512);
        assert_eq!(merged.total_bytes, 1024);
        assert_eq!(merged.speed_bps, 64);
        assert_eq!(merged.eta_seconds, 8);
        assert_eq!(merged.progress, 0.5);
        assert_eq!(merged.error, "warning");
    }

    #[test]
    fn snapshot_keeps_new_progress_when_status_changed() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_progress_v2(&ProgressV2 {
            download_id: 1,
            bytes_received: 512,
            total_bytes: 1024,
            speed_bps: 64,
            eta_seconds: 8,
            progress: 0.5,
            status: "ACTIVE".to_string(),
            error: String::new(),
        });

        let mut snapshot = row(1, Status::Paused, "a");
        snapshot.progress = 0.25;
        model.apply_snapshot(vec![snapshot]);
        let merged = model.row(1).unwrap();
        assert_eq!(merged.status, Status::Paused);
        assert_eq!(merged.progress, 0.25);
        // Metrics still carry over; only progress is status-gated.
        assert_eq!(merged.bytes_received, 512);
    }

    #[test]
    fn snapshot_ignores_v2_fields_on_incoming_rows() {
        let mut incoming = row(1, Status::Active, "a");
        incoming.has_v2 = true;
        incoming.bytes_received = 999;
        incoming.total_bytes = 1000;
        incoming.eta_seconds = 1;
        incoming.error = "stale".to_string();
        let mut model = Model::new();
        model.apply_snapshot(vec![incoming]);
        let stored = model.row(1).unwrap();
        assert!(!stored.has_v2);
        assert_eq!(stored.bytes_received, 0);
        assert_eq!(stored.total_bytes, 0);
        assert_eq!(stored.eta_seconds, 0);
        assert!(stored.error.is_empty());
    }

    #[test]
    fn snapshot_retains_multiple_pages() {
        let mut model = Model::new();
        let records = (0..1010).map(|index| row(index, Status::Queued, &format!("file-{index}")));
        model.apply_snapshot(records);
        assert_eq!(model.rows().len(), 1010);
        assert_eq!(model.rows().last().unwrap().id, 1009);
        model.filter.set_search("file-1009");
        assert_eq!(model.visible_count(), 1);
    }

    // -- Status transitions -------------------------------------------------

    #[test]
    fn v1_status_update_clears_v2_metrics() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_progress_v2(&ProgressV2 {
            download_id: 1,
            bytes_received: 100,
            total_bytes: 200,
            speed_bps: 10,
            eta_seconds: 10,
            progress: 0.5,
            status: "ACTIVE".to_string(),
            error: "boom".to_string(),
        });

        model.apply_status_update(1, Some("PAUSED"), 0.4);
        let updated = model.row(1).unwrap();
        assert_eq!(updated.status, Status::Paused);
        assert_eq!(updated.progress, 0.4);
        assert!(!updated.has_v2);
        assert_eq!(updated.bytes_received, 0);
        assert_eq!(updated.total_bytes, 0);
        assert_eq!(updated.speed_bps, 0);
        assert_eq!(updated.eta_seconds, UNKNOWN_ETA);
        assert!(updated.error.is_empty());
    }

    #[test]
    fn v1_status_update_with_empty_status_keeps_the_current_one() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_status_update(1, Some(""), 0.9);
        assert_eq!(model.row(1).unwrap().status, Status::Active);
        assert_eq!(model.row(1).unwrap().progress, 0.9);
    }

    #[test]
    fn v2_progress_update_sets_metrics_and_status() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_progress_v2(&ProgressV2 {
            download_id: 1,
            bytes_received: 10,
            total_bytes: 20,
            speed_bps: 5,
            eta_seconds: 2,
            progress: 0.5,
            status: "ACTIVE".to_string(),
            error: "note".to_string(),
        });
        let updated = model.row(1).unwrap();
        assert!(updated.has_v2);
        assert_eq!(updated.bytes_received, 10);
        assert_eq!(updated.total_bytes, 20);
        assert_eq!(updated.speed_bps, 5);
        assert_eq!(updated.eta_seconds, 2);
        assert_eq!(updated.progress, 0.5);
        assert_eq!(updated.error, "note");
    }

    #[test]
    fn updates_for_unknown_ids_are_ignored() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_status_update(99, Some("DONE"), 1.0);
        model.apply_progress_v2(&ProgressV2 {
            download_id: 99,
            ..ProgressV2::default()
        });
        model.apply_optimistic(99, Status::Done);
        assert_eq!(model.rows().len(), 1);
        assert_eq!(model.row(1).unwrap().status, Status::Active);
    }

    #[test]
    fn optimistic_update_changes_only_status() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_optimistic(1, Status::Paused);
        let updated = model.row(1).unwrap();
        assert_eq!(updated.status, Status::Paused);
        assert_eq!(updated.progress, 0.5);
    }

    #[test]
    fn local_row_is_inserted_at_the_front_as_queued() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Done, "a")]);
        model.add_local_row(2, "https://example.com/b", "/downloads/b");
        assert_eq!(model.rows().len(), 2);
        let first = &model.rows()[0];
        assert_eq!(first.id, 2);
        assert_eq!(first.status, Status::Queued);
        assert_eq!(first.progress, 0.0);
        assert_eq!(first.filename(), "b");
    }

    #[test]
    fn local_row_preserves_older_history() {
        let mut model = Model::new();
        let records = (0..900).map(|index| row(index as u32, Status::Queued, "a"));
        model.apply_snapshot(records);
        model.add_local_row(999, "https://example.com/new", "/downloads/new");
        assert_eq!(model.rows().len(), 901);
        assert_eq!(model.rows()[0].id, 999);
        assert!(model.row(899).is_some());
    }

    #[test]
    fn remove_row_deletes_it_and_clears_selection() {
        let mut model = Model::new();
        model.apply_snapshot(vec![
            row(1, Status::Active, "a"),
            row(2, Status::Active, "b"),
        ]);
        model.select(Some(1));
        model.remove_row(1);
        assert!(model.row(1).is_none());
        assert_eq!(model.selected_id(), None);
        model.remove_row(1234);
        assert_eq!(model.rows().len(), 1);
    }

    #[test]
    fn selection_tracks_visible_download_ids_through_refresh_and_sort() {
        let mut model = Model::new();
        model.set_rows(vec![
            row_in_category(1, 1, "a.txt"),
            row_in_category(2, 1, "b.txt"),
            row_in_category(3, 1, "c.txt"),
            row_in_category(4, 2, "d.zip"),
        ]);
        model.filter.set_category(Some(1));
        model.select(Some(1));
        assert_eq!(model.selected_id(), Some(1));
        model.toggle_selection(3);
        assert!(model.is_selected(1) && model.is_selected(3));
        model.toggle_selection(1);
        assert_eq!(model.selected_id(), Some(3));
        model.select_range(2, None);
        assert!(model.is_selected(1) && model.is_selected(2) && !model.is_selected(3));
        model.select_visible();
        assert_eq!(model.selected_rows().count(), 3);
        assert!(!model.is_selected(4));
        let refreshed = model.rows().iter().rev().cloned().collect::<Vec<_>>();
        model.apply_snapshot(refreshed);
        model.set_sort(DownloadSort::NameDescending);
        assert_eq!(model.visible_rows()[0].id, 3);
        assert!(model.is_selected(1) && model.is_selected(2) && model.is_selected(3));
        model.remove_row(2);
        assert!(!model.is_selected(2));
        model.select(None);
        assert_eq!(model.selected_rows().count(), 0);
    }

    #[test]
    fn selection_is_cleared_when_the_filter_hides_the_row() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a"), row(2, Status::Done, "b")]);
        model.select(Some(2));
        model.sync_selection();
        assert_eq!(model.selected_id(), Some(2));

        model.filter.set_tab(Tab::Downloading);
        model.sync_selection();
        assert_eq!(model.selected_id(), None);
    }

    #[test]
    fn zero_id_is_not_selectable() {
        let mut model = Model::new();
        model.select(Some(0));
        assert_eq!(model.selected_id(), None);
    }

    #[test]
    fn queue_refresh_preserves_assignment_until_queue_deleted() {
        let mut model = Model::new();
        let queue = Queue {
            id: 7,
            name: "Night".into(),
            ..Queue::default()
        };
        model.apply_queues(vec![queue.clone()]);
        model.dialogs.add.queue_id = 7;
        model.apply_queues(vec![Queue {
            name: "Renamed".into(),
            ..queue
        }]);
        assert_eq!(model.dialogs.add.queue_id, 7);
        model.apply_queues(vec![]);
        assert_eq!(model.dialogs.add.queue_id, 0);
    }

    #[test]
    fn oversized_category_lists_are_rejected() {
        let mut model = Model::new();
        model.apply_categories(vec![Category {
            id: 1,
            name: "kept".to_string(),
            ..Category::default()
        }]);
        let categories = (0..MAX_CATEGORIES + 5)
            .map(|index| Category {
                id: index as u32,
                name: format!("category {index}"),
                ..Category::default()
            })
            .collect();
        model.apply_categories(categories);
        assert_eq!(model.categories().len(), 1);
        assert_eq!(model.category(1).unwrap().name, "kept");
    }

    #[test]
    fn clear_resets_everything() {
        let mut model = Model::new();
        model.apply_snapshot(vec![row(1, Status::Active, "a")]);
        model.apply_queues(vec![Queue::default()]);
        model.apply_categories(vec![Category::default()]);
        model.select(Some(1));
        model.clear();
        assert!(model.rows().is_empty());
        assert!(model.queues().is_empty());
        assert!(model.categories().is_empty());
        assert_eq!(model.selected_id(), None);
    }

    #[test]
    fn category_counts_count_rows_per_category() {
        let mut model = Model::new();
        model.apply_snapshot(vec![
            row_in_category(1, 1, "a"),
            row_in_category(2, 1, "b"),
            row_in_category(3, 2, "c"),
        ]);
        assert_eq!(model.count_in_category(1), 2);
        assert_eq!(model.count_in_category(2), 1);
        assert_eq!(model.count_in_category(3), 0);
    }

    #[test]
    fn category_selection_resets_when_the_category_disappears() {
        let mut model = Model::new();
        model.apply_categories(vec![Category {
            id: 4,
            name: "Video".to_string(),
            ..Category::default()
        }]);
        model.filter.set_category(Some(4));
        model.apply_categories(Vec::new());
        assert_eq!(model.filter.category(), None);
    }

    #[test]
    fn set_rows_replaces_without_merging_and_caps() {
        let mut model = Model::new();
        let mut incoming = row(1, Status::Active, "a");
        incoming.has_v2 = true;
        incoming.bytes_received = 42;
        model.set_rows(vec![incoming]);
        assert!(model.row(1).unwrap().has_v2);
        assert_eq!(model.row(1).unwrap().bytes_received, 42);

        let records = (0..1003).map(|index| row(index as u32, Status::Queued, "a"));
        model.set_rows(records.collect());
        assert_eq!(model.rows().len(), 1003);
    }

    #[test]
    fn mock_app_model_has_consistent_counts() {
        let app = AppModel::mock();
        assert!(app.connected);
        assert_eq!(app.total_count(), 10);
        assert_eq!(app.downloads.categories().len(), 5);
        assert_eq!(app.category_count(None), 10);
        for category in 1..=5 {
            assert_eq!(app.category_count(Some(category)), 2);
        }
        assert_eq!(app.tab_count(Tab::All), 10);
        assert_eq!(app.tab_count(Tab::Downloading), 4);
        assert_eq!(app.tab_count(Tab::Completed), 5);

        let active = app.downloads.row(2).unwrap();
        assert_eq!(active.status, Status::Active);
        assert!(active.has_v2);
        assert!(active.total_bytes > active.bytes_received);
        assert_eq!(active.speed_bps, 3_400_000);
        assert_eq!(active.eta_seconds, 9);
        assert_eq!(app.downloads.row(5).unwrap().error, "connection reset");
    }

    #[test]
    fn active_count_counts_only_transferring_rows() {
        let mut app = AppModel::mock();
        assert_eq!(app.active_count(), 1);
        app.downloads.apply_optimistic(3, Status::Active);
        assert_eq!(app.active_count(), 2);
        app.downloads.apply_optimistic(2, Status::Paused);
        assert_eq!(app.active_count(), 1);
    }

    #[test]
    fn mock_app_model_filters_and_selects() {
        let mut app = AppModel::mock();
        app.downloads.filter.set_category(Some(4));
        assert_eq!(app.visible_downloads().len(), 2);

        app.downloads.filter.set_tab(Tab::Downloading);
        assert_eq!(app.visible_downloads().len(), 2);

        app.downloads.filter.set_search("documentary");
        let visible = app.visible_downloads();
        assert_eq!(visible.len(), 1);
        assert_eq!(visible[0].id, 9);

        app.downloads.select(Some(9));
        assert_eq!(app.selected_row().unwrap().id, 9);

        app.downloads.filter.set_category(Some(1));
        app.downloads.sync_selection();
        assert!(app.selected_row().is_none());
    }

    // -- Formatting ---------------------------------------------------------

    #[test]
    fn schedule_validation_matches_the_c_rules() {
        assert!(schedule_valid("", ""));
        assert!(schedule_valid("09:00", "17:30"));
        assert!(!schedule_valid("09:00", ""));
        assert!(!schedule_valid("", "17:30"));
        assert!(!schedule_valid("9:00", "17:30"));
        assert!(!schedule_valid("09:0", "17:30"));
        assert!(!schedule_valid("24:00", "17:30"));
        assert!(!schedule_valid("09:60", "17:30"));
        assert!(!schedule_valid("09:00", "09:00"));
        assert!(!schedule_valid("aa:bb", "17:30"));
    }

    #[test]
    fn http_url_validation_matches_the_c_rules() {
        assert!(is_http_url("https://example.com/file.zip"));
        assert!(is_http_url("http://example.com"));
        assert!(!is_http_url("ftp://example.com"));
        assert!(!is_http_url("https://"));
        assert!(!is_http_url("https:///path"));
        assert!(!is_http_url("https:// example.com"));
        assert!(!is_http_url("https://example.com/a b"));
        assert!(!is_http_url("example.com"));
    }

    // -- Drafts -------------------------------------------------------------

    #[test]
    fn mirror_urls_trim_deduplicate_and_validate() {
        assert_eq!(
            parse_mirror_urls("  HTTPS://EXAMPLE.COM:443/a#part \r\nhttps://example.com/a\n\nhttp://mirror.test/B", "").unwrap(),
            ["HTTPS://EXAMPLE.COM:443/a#part", "http://mirror.test/B"]
        );
        assert!(
            parse_mirror_urls("https://EXAMPLE.COM:443/a#part", "https://example.com/a")
                .unwrap()
                .is_empty()
        );
        for invalid in [
            "ftp://mirror.test/file",
            "https:///file",
            "http://host:nope",
            "https://host/a b",
            "http://u@",
        ] {
            assert_eq!(
                parse_mirror_urls(invalid, ""),
                Err(DraftError::InvalidMirror)
            );
        }
        let lines = (0..9)
            .map(|i| format!("https://mirror.test/{i}"))
            .collect::<Vec<_>>();
        assert_eq!(
            parse_mirror_urls(&lines[..8].join("\n"), "").unwrap().len(),
            8
        );
        assert_eq!(
            parse_mirror_urls(&lines.join("\n"), ""),
            Err(DraftError::TooManyMirrors)
        );
    }

    #[test]
    fn add_draft_validates_url_folder_and_speed_limit() {
        let mut draft = AddDownloadDraft::new(crate::platform::test_download_directory());
        assert_eq!(draft.validate(), Err(DraftError::MissingUrl));

        draft.url = "https://example.com/file".to_string();
        assert_eq!(draft.validate(), Ok(0));

        draft.url = "ftp://example.com/file".to_string();
        assert_eq!(draft.validate(), Err(DraftError::InvalidUrl));
        draft.url = "https://example.com/file".to_string();

        draft.speed_limit = BandwidthLimit::from_bytes(5_000_000);
        assert_eq!(draft.validate(), Ok(5_000_000));

        draft.speed_limit.amount = "1000000001".to_string();
        assert_eq!(
            draft.validate(),
            Err(DraftError::InvalidSpeedLimit(SpeedLimitError::TooHigh))
        );

        draft.speed_limit.amount = "fast".to_string();
        assert_eq!(
            draft.validate(),
            Err(DraftError::InvalidSpeedLimit(
                SpeedLimitError::InvalidAmount
            ))
        );

        draft.speed_limit.enabled = false;
        draft.folder.clear();
        assert_eq!(draft.validate(), Err(DraftError::MissingFolder));
    }

    #[test]
    fn add_draft_reset_restores_defaults() {
        let mut draft = AddDownloadDraft::new("/tmp");
        draft.url = "https://example.com".to_string();
        draft.cookie = "c".to_string();
        draft.referrer = "r".to_string();
        draft.headers = "h".to_string();
        draft.sha256 = "s".to_string();
        draft.speed_limit = BandwidthLimit::from_bytes(42);
        draft.queue_id = 3;
        draft.advanced = true;
        draft.folder_explicit = true;

        draft.reset("/home/me/Downloads");
        assert_eq!(draft, AddDownloadDraft::new("/home/me/Downloads"));
    }

    #[test]
    fn queue_draft_validates_and_normalizes() {
        let mut draft = QueueDraft {
            name: "Night".to_string(),
            priority_text: "5".to_string(),
            max_concurrent_text: "2".to_string(),
            schedule_start: "23:00".to_string(),
            schedule_stop: "06:00".to_string(),
            post_action: String::new(),
            ..QueueDraft::default()
        };
        let queue = draft.validate(|_| true).unwrap();
        assert_eq!(queue.name, "Night");
        assert_eq!(queue.priority, 5);
        assert_eq!(queue.max_concurrent, 2);
        assert_eq!(queue.post_action, "none");

        draft.name.clear();
        assert_eq!(draft.validate(|_| true), Err(DraftError::MissingName));

        draft.name = "Night".to_string();
        draft.priority_text = "1001".to_string();
        assert_eq!(draft.validate(|_| true), Err(DraftError::InvalidPriority));

        draft.priority_text = "1".to_string();
        draft.max_concurrent_text = "65".to_string();
        assert_eq!(
            draft.validate(|_| true),
            Err(DraftError::InvalidMaxConcurrent)
        );

        draft.max_concurrent_text = "2".to_string();
        draft.schedule_stop = "23:00".to_string();
        assert_eq!(draft.validate(|_| true), Err(DraftError::InvalidSchedule));

        draft.schedule_stop = "06:00".to_string();
        draft.post_action = "shutdown".to_string();
        assert_eq!(
            draft.validate(|_| false),
            Err(DraftError::PostActionDisabled)
        );
        assert!(draft.validate(|_| true).is_ok());

        draft.post_action = "command".to_string();
        assert_eq!(draft.validate(|_| true), Err(DraftError::MissingCommand));
        draft.post_action_arg = "notify-send done".to_string();
        assert!(draft.validate(|_| true).is_ok());
    }

    #[test]
    fn queue_quotas_round_trip_byte_precision() {
        for bytes in [0, 1, 1_250_000, 3_000_000_000, i64::MAX] {
            assert_eq!(parse_quota(&format_quota(bytes)), Ok(bytes));
        }
        assert_eq!(parse_quota("1.5 GB"), Ok(1_500_000_000));
        for invalid in ["MB", "1. MB", "1.0000001 MB", "9223372036854.775808 MB"] {
            assert_eq!(parse_quota(invalid), Err(DraftError::InvalidQuota));
        }
    }

    #[test]
    fn queue_draft_round_trips_an_existing_queue() {
        let queue = Queue {
            id: 7,
            name: "Batch".to_string(),
            priority: 3,
            max_concurrent: 1,
            schedule_start: "01:00".to_string(),
            schedule_stop: "02:00".to_string(),
            post_action: "sleep".to_string(),
            post_action_arg: String::new(),
            created_at: 123,
            ..Queue::default()
        };
        let draft = QueueDraft::from_queue(&queue);
        let validated = draft.validate(|_| true).unwrap();
        assert_eq!(validated.id, 7);
        assert_eq!(validated.name, "Batch");
        assert_eq!(validated.priority, 3);
        assert_eq!(validated.post_action, "sleep");
    }

    #[test]
    fn category_draft_requires_a_name() {
        let mut draft = CategoryDraft::default();
        assert_eq!(draft.validate(), Err(DraftError::MissingName));
        draft.name = "Videos".to_string();
        assert_eq!(draft.validate(), Err(DraftError::ReservedCategory));
        draft.name = "Films".into();
        draft.extensions = "mp4,mkv".into();
        draft.default_dir = "../videos".into();
        assert_eq!(draft.validate(), Err(DraftError::InvalidFolder));
        draft.default_dir = "Films".into();
        let mut model = Model::new();
        draft.id = 22;
        model.apply_categories(vec![draft.validate().unwrap()]);
        assert!(model.category(22).unwrap().is_custom());
        model.filter.set_category(Some(22));
        draft.name = "Cinema".into();
        model.apply_categories(vec![draft.validate().unwrap()]);
        assert_eq!(model.category(22).unwrap().name, "Cinema");
        assert_eq!(model.filter.category(), Some(22));
        model.apply_categories(vec![]);
        assert!(model.category(22).is_none());
        assert_eq!(model.filter.category(), None);
    }

    #[test]
    fn dialog_state_opens_and_closes_modals() {
        let mut dialogs = DialogState::default();
        assert_eq!(dialogs.active, None);

        dialogs.open(Dialog::AddDownload);
        assert!(dialogs.is_open(Dialog::AddDownload));
        dialogs.close();
        assert_eq!(dialogs.active, None);

        dialogs.open_details(42);
        assert!(dialogs.is_open(Dialog::Details));
        assert_eq!(dialogs.details_id, Some(42));

        let queue = Queue {
            id: 2,
            name: "Edit me".to_string(),
            ..Queue::default()
        };
        dialogs.open_queue_edit(Some(&queue));
        assert!(dialogs.is_open(Dialog::QueueEdit));
        assert_eq!(dialogs.queue.name, "Edit me");
        dialogs.open_queue_edit(None);
        assert!(dialogs.is_open(Dialog::QueueAdd));
        assert_eq!(dialogs.queue, QueueDraft::default());

        let category = Category {
            id: 4,
            name: "Docs".to_string(),
            ..Category::default()
        };
        dialogs.open_category_edit(Some(&category));
        assert!(dialogs.is_open(Dialog::CategoryEdit));
        assert_eq!(dialogs.category.name, "Docs");
    }

    #[test]
    fn draft_error_messages_are_human_readable() {
        assert_eq!(DraftError::MissingUrl.to_string(), "Enter a URL.");
        assert_eq!(
            DraftError::InvalidSpeedLimit(SpeedLimitError::TooHigh).to_string(),
            "Enter a speed of at most 1,000,000,000 B/s."
        );
    }

    #[test]
    fn update_status_parses_daemon_json_and_banner_text() {
        let value = serde_json::json!({
            "ok": true,
            "checked": true,
            "available": true,
            "managed": true,
            "install_source": "deb",
            "update_command": "sudo apt update && sudo apt upgrade cdm",
            "current_version": "0.3.1-rc1",
            "latest_version": "0.4.0",
            "channel": "stable",
            "mode": "notify",
            "decision": "update",
            "message": "a newer release is available",
            "notes_url": "https://example.test/v0.4.0",
            "last_check": 1_767_225_600
        });
        let status = UpdateStatus::from_json(&value).expect("valid status object");
        assert!(status.banner_visible());
        assert_eq!(
            status.banner_text(),
            "cdm 0.4.0 is available (you have 0.3.1-rc1)."
        );
        assert!(status.update_command.starts_with("sudo apt"));
        assert!(!status.can_apply);
        assert_eq!(UpdateStatus::from_json(&serde_json::json!([])), None);
    }

    #[test]
    fn epoch_formatting_is_utc_and_never_is_zero() {
        assert_eq!(format_epoch_utc(0), "never");
        assert_eq!(format_epoch_utc(1_767_225_600), "2026-01-01 00:00 UTC");
    }
}
