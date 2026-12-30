//! Logical geometry and text roles for the desktop interface.

use gpui_kit::{FontWeight, Rems, Styled, px, rems};

pub(super) const LABEL_GAP: f32 = 4.;
pub(super) const GAP: f32 = 8.;
pub(super) const INSET: f32 = 12.;
pub(super) const REGION: f32 = 16.;
pub(super) const FORM_INSET: f32 = 20.;
pub(super) const SECTION: f32 = 24.;
pub(super) const CONTROL: f32 = 32.;
pub(super) const INLINE: f32 = 28.;
pub(super) const STROKE: f32 = 1.;
pub(super) const FOCUS_STROKE: f32 = 2.;
pub(super) const TRACK_RADIUS: f32 = 2.;
pub(super) const BADGE_RADIUS: f32 = 4.;
pub(super) const CONTROL_RADIUS: f32 = 6.;
pub(super) const OVERLAY_RADIUS: f32 = 8.;
pub(super) const ICON_SMALL: f32 = 12.;
pub(super) const ICON: f32 = 16.;
pub(super) const ICON_FILE: f32 = 20.;
pub(super) const ICON_EMPTY: f32 = 24.;
pub(super) const TOOLBAR: f32 = 48.;
pub(super) const FOOTER: f32 = 28.;
pub(super) const SIDEBAR: f32 = 184.;
pub(super) const DRAWER: f32 = 192.;
pub(super) const DRAWER_AT: f32 = 760.;
pub(super) const COMPACT_AT: f32 = 720.;
pub(super) const NARROW_AT: f32 = 520.;
pub(super) const SHORT_ADD_AT: f32 = 440.;
pub(super) const MIN_CLIENT: f32 = 320.;
pub(super) const MAIN_WIDTH: f32 = 1120.;
pub(super) const MAIN_HEIGHT: f32 = 700.;
pub(super) const SEARCH_MIN: f32 = 160.;
pub(super) const SEARCH_MAX: f32 = 240.;
pub(super) const FORM_WIDTH: f32 = 480.;
pub(super) const STACK_BROWSE_AT: f32 = 400.;
pub(super) const SETTINGS_WIDTH: Rems = rems(64.);
pub(super) const SETTINGS_COLUMNS_AT: Rems = rems(42.);
pub(super) const SETTINGS_LABEL: Rems = rems(16.);
pub(super) const SETTINGS_SELECT: f32 = 224.;
pub(super) const SETTINGS_NUMBER: Rems = rems(8.);
pub(super) const SETTINGS_TEXT: Rems = rems(36.);

pub(crate) const FONT_FAMILY: &str = "Inter";
pub(crate) const MONO_FONT_FAMILY: &str = "JetBrains Mono";
pub(super) const BODY_SIZE: f32 = 13.;
pub(super) const TITLE_LINE_HEIGHT: f32 = 24.;

#[derive(Clone, Copy)]
pub(super) enum Text {
    Title,
    Section,
    Action,
    Body,
    Column,
    Help,
    Metric,
}

impl Text {
    pub(super) fn style<T: Styled>(self, element: T) -> T {
        let (size, line, weight) = match self {
            Self::Title => (18., TITLE_LINE_HEIGHT, FontWeight::SEMIBOLD),
            Self::Section => (14., 20., FontWeight::SEMIBOLD),
            Self::Action => (BODY_SIZE, 20., FontWeight::MEDIUM),
            Self::Body => (BODY_SIZE, 20., FontWeight::NORMAL),
            Self::Column => (12., 16., FontWeight::MEDIUM),
            Self::Help | Self::Metric => (12., 16., FontWeight::NORMAL),
        };
        element
            .text_size(px(size))
            .line_height(px(line))
            .font_weight(weight)
            .font_family(if matches!(self, Self::Metric) {
                MONO_FONT_FAMILY
            } else {
                FONT_FAMILY
            })
    }
}

/// Broad file classes keep type recognition useful without giving every
/// extension its own color.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum FileKind {
    Media,
    Archive,
    Installer,
    Document,
    Other,
}

impl FileKind {
    pub(crate) fn from_extension(extension: &str) -> Self {
        let extension = extension.trim_start_matches('.').to_ascii_lowercase();
        match extension.as_str() {
            "mp4" | "mkv" | "avi" | "mov" | "webm" | "m4v" | "mp3" | "ogg" | "flac" | "wav"
            | "m4a" | "aac" | "opus" | "jpg" | "jpeg" | "png" | "gif" | "webp" | "svg" => {
                Self::Media
            }
            "zip" | "7z" | "rar" | "tar" | "gz" | "tgz" | "bz2" | "xz" | "zst" | "iso" | "img" => {
                Self::Archive
            }
            "apk" | "exe" | "msi" | "appimage" | "deb" | "rpm" | "dmg" | "pkg" => Self::Installer,
            "pdf" | "doc" | "docx" | "txt" | "md" | "rtf" | "odt" | "xls" | "xlsx" | "csv"
            | "ppt" | "pptx" => Self::Document,
            _ => Self::Other,
        }
    }
}

pub(super) const TABLE_WIDE_AT: f32 = 900.;
pub(super) const HEADER: f32 = 28.;
pub(super) const ROW: f32 = 44.;
pub(super) const ROW_COMPACT: f32 = 56.;
pub(super) const ROW_STACKED: f32 = 76.;
pub(super) const FILE_MIN: f32 = 188.;
pub(super) const PROGRESS_WIDE: f32 = 132.;
pub(super) const PROGRESS_COMPACT: f32 = 104.;
pub(super) const ETA_COLUMN: f32 = 76.;
pub(super) const SPEED_COLUMN: f32 = 100.;
pub(super) const SIZE_COLUMN: f32 = 88.;
pub(super) const STATUS_COLUMN: f32 = 108.;
pub(super) const SELECTION_COLUMN: f32 = 20.;
pub(super) const ACTIONS_COLUMN: f32 = 64.;
pub(super) const TRACK: f32 = 4.;
pub(super) const BADGE_HEIGHT: f32 = 20.;

pub(super) const OFFER_HEIGHT: f32 = 284.;
pub(super) const FORM_HEIGHT_MIN: f32 = 248.;
pub(super) const WORK_AREA_FRACTION: f32 = 0.85;

pub(super) const HOVER_DURATION: std::time::Duration = std::time::Duration::from_millis(100);
pub(super) const DISCLOSURE_DURATION: std::time::Duration = std::time::Duration::from_millis(120);
pub(super) const LEGACY_CONFIRM_WIDTH: f32 = 540.;
pub(super) const DETAILS_WIDTH: f32 = 620.;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn file_kind_recognizes_categories_case_insensitively() {
        for extension in ["MP4", "mp3", ".PNG"] {
            assert_eq!(FileKind::from_extension(extension), FileKind::Media);
        }
        for extension in ["ZIP", "tar", "gz"] {
            assert_eq!(FileKind::from_extension(extension), FileKind::Archive);
        }
        for extension in ["APK", "AppImage", "deb"] {
            assert_eq!(FileKind::from_extension(extension), FileKind::Installer);
        }
        assert_eq!(FileKind::from_extension("PDF"), FileKind::Document);
        assert_eq!(FileKind::from_extension(""), FileKind::Other);
        assert_eq!(FileKind::from_extension("unknown"), FileKind::Other);
    }
}
