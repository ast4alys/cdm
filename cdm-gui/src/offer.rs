//! Pure state for the standalone browser-offer window.

use std::path::Path;

use crate::ipc::browser::{
    BrowserMediaInfo, BrowserMediaKind, BrowserOffer, BrowserProgress, MediaSelection, OfferTrack,
};
use crate::ipc::{AddOutcome, EventProgressV2};
use crate::model::{UNKNOWN_ETA, is_http_url};

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum OfferPhase {
    #[default]
    Review,
    Progress,
}

#[derive(Clone, Debug)]
pub struct OfferModel {
    pub offer: BrowserOffer,
    pub context_flags: u32,
    pub media_kind: BrowserMediaKind,
    pub media_info: Option<BrowserMediaInfo>,
    pub filename: String,
    filename_edited: bool,
    pub folder: String,
    pub selection: MediaSelection,
    pub phase: OfferPhase,
    pub duplicate: bool,
    pub download_id: u32,
    pub destination: String,
    pub progress: BrowserProgress,
    pub rich_progress: Option<EventProgressV2>,
    pub error: Option<String>,
    pub submitting: bool,
    pub media_pending: bool,
    pub media_failed: bool,
}

impl OfferModel {
    pub fn new(
        offer: BrowserOffer,
        context_flags: u32,
        media_kind: BrowserMediaKind,
        media_info: Option<BrowserMediaInfo>,
        default_folder: String,
    ) -> Self {
        let filename = crate::platform::sanitize_suggested_filename(&normalized_filename(
            &offer.filename,
            media_kind,
        ));
        let mut model = Self {
            offer,
            context_flags,
            media_kind,
            media_info: None,
            filename,
            filename_edited: false,
            folder: default_folder,
            selection: MediaSelection::default(),
            phase: OfferPhase::Review,
            duplicate: false,
            download_id: 0,
            destination: String::new(),
            progress: BrowserProgress::default(),
            rich_progress: None,
            error: None,
            submitting: false,
            media_pending: false,
            media_failed: false,
        };
        if let Some(info) = media_info {
            model.apply_media_info(info);
        }
        model
    }

    pub(crate) fn apply_media_info(&mut self, mut info: BrowserMediaInfo) {
        if matches!(info.status.as_str(), "error" | "unsupported") {
            self.media_failed = true;
            self.error = info
                .error
                .take()
                .or_else(|| Some("Download options are unavailable.".into()));
        }
        if let Some(filename) = &info.filename {
            self.apply_suggested_filename(filename);
        }
        if self.media_kind == BrowserMediaKind::Hls && info.mp4_output && !self.filename_edited {
            let filename = format!("{}.mp4", self.filename.trim_end_matches(".ts"));
            self.filename = crate::platform::sanitize_suggested_filename(&filename);
        }
        self.selection = info.selection.clone();
        info.variants
            .sort_by_key(|track| std::cmp::Reverse((track.height, track.width, track.bandwidth)));
        let mut heights = std::collections::HashSet::new();
        if let Some(chosen) = info
            .variants
            .iter()
            .find(|track| track.id == self.selection.video)
        {
            heights.insert(chosen.height);
        }
        info.variants.retain(|track| {
            track.supported
                && (track.height == 0
                    || track.id == self.selection.video
                    || heights.insert(track.height))
        });
        for track in &mut info.variants {
            if track.height > 0 {
                track.label = format!("{}p", track.height);
            }
        }
        if self.selection.video.is_empty() {
            self.selection.video = info
                .variants
                .iter()
                .find(|track| track.supported)
                .map(|track| track.id.clone())
                .unwrap_or_default();
        }
        self.media_info = Some(info);
    }

    pub fn is_v3(&self) -> bool {
        self.media_info
            .as_ref()
            .is_some_and(|info| info.offer_version == 3)
    }

    pub fn edit_filename(&mut self, filename: String) {
        if filename != self.filename {
            self.filename_edited = true;
            self.filename = filename;
        }
    }

    pub fn auto_filename(&self) -> bool {
        !self.filename_edited
            && matches!(
                self.media_kind,
                BrowserMediaKind::None | BrowserMediaKind::Video
            )
    }

    pub fn apply_suggested_filename(&mut self, filename: &str) {
        if self.phase == OfferPhase::Review && self.auto_filename() && !filename.is_empty() {
            let suggestion = crate::platform::sanitize_suggested_filename(filename);
            if filename_valid(&suggestion) {
                self.filename = suggestion;
            }
        }
    }

    pub fn should_dismiss_on_close(&self) -> bool {
        self.phase == OfferPhase::Review && self.offer.offer_id != 0
    }

    pub fn validate(&self) -> Result<String, String> {
        if !is_http_url(&self.offer.url) {
            return Err("The download URL is not valid.".into());
        }
        join_path(&self.folder, &self.filename)
    }

    pub fn confirm_started(&mut self, outcome: AddOutcome, destination: String) -> bool {
        self.submitting = false;
        if outcome.id == 0 || (!outcome.result.is_ok() && !outcome.is_duplicate()) {
            self.error = Some(
                match outcome.result {
                    crate::ipc::IpcResult::NotFound => {
                        "The daemon no longer has this offer. Close the browser offer and try again."
                    }
                    crate::ipc::IpcResult::Rejected => {
                        "The daemon rejected this offer. Check site exclusions and filters."
                    }
                    _ => {
                        "The daemon could not reserve the destination or enqueue the download. Choose an allowed download folder or check the daemon log."
                    }
                }
                .into(),
            );
            return false;
        }
        self.duplicate = outcome.is_duplicate();
        self.download_id = outcome.id;
        self.destination = destination;
        self.phase = OfferPhase::Progress;
        self.error = None;
        true
    }

    pub fn apply_legacy_progress(&mut self, progress: BrowserProgress) {
        if progress.download_id != self.download_id {
            return;
        }
        if !progress.dest_path.is_empty() {
            self.destination = progress.dest_path.clone();
            if let Some(filename) = Path::new(&progress.dest_path)
                .file_name()
                .and_then(|name| name.to_str())
            {
                self.filename = filename.to_string();
            }
        }
        if progress.status.eq_ignore_ascii_case("CANCELED")
            || (progress.status.eq_ignore_ascii_case("DONE") && !self.is_done())
        {
            self.rich_progress = None;
        }
        self.progress = progress;
    }

    pub fn apply_rich_progress(&mut self, progress: EventProgressV2) {
        if progress.download_id == self.download_id {
            self.rich_progress = Some(progress);
        }
    }

    pub fn status(&self) -> &str {
        self.rich_progress
            .as_ref()
            .map(|progress| progress.status.as_str())
            .unwrap_or(self.progress.status.as_str())
    }

    pub fn is_done(&self) -> bool {
        self.status().eq_ignore_ascii_case("DONE")
    }

    /// The browser progress snapshot carries the final destination path.
    pub fn completed_destination(&self) -> Option<&str> {
        (self.progress.status.eq_ignore_ascii_case("DONE") && !self.progress.dest_path.is_empty())
            .then_some(self.progress.dest_path.as_str())
    }

    pub fn is_stopped(&self) -> bool {
        self.is_failed() || self.is_canceled()
    }

    pub fn is_failed(&self) -> bool {
        self.status().eq_ignore_ascii_case("ERROR")
    }

    pub fn is_canceled(&self) -> bool {
        self.status().eq_ignore_ascii_case("CANCELED")
    }

    pub fn is_finishing(&self) -> bool {
        !self.is_done()
            && !self.is_stopped()
            && (self.status().eq_ignore_ascii_case("FINISHING")
                || self.progress.status.eq_ignore_ascii_case("FINISHING"))
    }

    pub fn progress_fraction(&self) -> f32 {
        if self.is_done() {
            return 1.0;
        }
        if let Some(progress) = &self.rich_progress
            && progress.progress.is_finite()
            && progress.progress >= 0.0
        {
            return progress.progress;
        }
        let received = self.bytes_received();
        if self.total_bytes() > 0 {
            return (received as f64 / self.total_bytes() as f64).min(1.0) as f32;
        }
        let hinted_total = self.hinted_total_bytes();
        if hinted_total > received {
            return (received as f64 / hinted_total as f64).min(0.99) as f32;
        }
        // Older daemons can send an ETA based on an estimate while omitting
        // the progress fraction. Use the same remaining-byte approximation.
        if let Some(progress) = &self.rich_progress
            && received > 0
            && progress.speed_bps > 0
            && progress.eta_seconds > 0
            && progress.eta_seconds != UNKNOWN_ETA
        {
            let remaining = progress.speed_bps as f64 * progress.eta_seconds as f64;
            return (received as f64 / (received as f64 + remaining)).min(0.99) as f32;
        }
        -1.0
    }

    pub fn bytes_received(&self) -> u64 {
        self.rich_progress
            .as_ref()
            .map(|progress| progress.bytes_received)
            .unwrap_or(self.progress.bytes_received)
    }

    pub fn total_bytes(&self) -> u64 {
        self.rich_progress
            .as_ref()
            .map(|progress| progress.total_bytes)
            .unwrap_or(self.progress.total_bytes)
    }

    pub fn speed_bps(&self) -> u64 {
        self.rich_progress
            .as_ref()
            .map(|progress| progress.speed_bps)
            .unwrap_or(0)
    }

    pub fn eta_seconds(&self) -> u64 {
        let eta = self
            .rich_progress
            .as_ref()
            .map_or(UNKNOWN_ETA, |progress| progress.eta_seconds);
        if eta != UNKNOWN_ETA {
            return eta;
        }

        let speed = self.speed_bps();
        if speed == 0 {
            return UNKNOWN_ETA;
        }
        let total = self.total_bytes();
        let received = self.bytes_received();
        if total > 0 {
            return total.saturating_sub(received).div_ceil(speed);
        }

        let hinted_total = self.hinted_total_bytes();
        if hinted_total > received {
            return (hinted_total - received).div_ceil(speed);
        }
        UNKNOWN_ETA
    }

    fn hinted_total_bytes(&self) -> u64 {
        // Manifest lengths describe the playlist, not the media.
        if matches!(
            self.media_kind,
            BrowserMediaKind::None | BrowserMediaKind::Video
        ) && !self.duplicate
        {
            self.offer.total_bytes
        } else {
            0
        }
    }

    pub fn daemon_error(&self) -> Option<&str> {
        self.rich_progress
            .as_ref()
            .map(|progress| progress.error.as_str())
            .filter(|error| !error.is_empty())
            .or_else(|| (!self.progress.error.is_empty()).then_some(self.progress.error.as_str()))
    }
}

pub fn filename_valid(filename: &str) -> bool {
    !filename.is_empty()
        && filename != "."
        && filename != ".."
        && !filename.contains(['/', '\\', '\0'])
        && Path::new(filename).file_name() == Some(filename.as_ref())
        && filename.len() < 512
}

pub fn normalized_filename(filename: &str, kind: BrowserMediaKind) -> String {
    let extension = match kind {
        BrowserMediaKind::Hls => Some(".ts"),
        BrowserMediaKind::Dash => Some(".mp4"),
        _ => None,
    };
    let Some(extension) = extension else {
        return filename.to_string();
    };
    let stem = filename
        .rsplit_once('.')
        .map(|(stem, _)| stem)
        .unwrap_or(filename);
    format!("{stem}{extension}")
}

pub fn join_path(folder: &str, filename: &str) -> Result<String, String> {
    if folder.trim().is_empty() {
        return Err("Choose a destination folder.".into());
    }
    if !filename_valid(filename) {
        return Err("Choose a valid filename.".into());
    }
    let folder = Path::new(folder);
    crate::platform::validate_download_path(folder)?;
    let path = folder.join(filename);
    crate::platform::validate_download_path(&path)?;
    // Both input strings already contain valid UTF-8.
    Ok(path.to_string_lossy().into_owned())
}

pub fn track_choices(tracks: &[OfferTrack], default_label: Option<&str>) -> Vec<OfferTrack> {
    let mut choices = Vec::new();
    if let Some(label) = default_label {
        choices.push(OfferTrack {
            label: label.into(),
            supported: true,
            ..OfferTrack::default()
        });
    }
    choices.extend(tracks.iter().filter(|track| track.supported).cloned());
    choices
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::ipc::IpcResult;

    fn model() -> OfferModel {
        OfferModel::new(
            BrowserOffer {
                offer_id: 4,
                url: "https://example.invalid/master.m3u8".into(),
                filename: "master.m3u8".into(),
                ..BrowserOffer::default()
            },
            0,
            BrowserMediaKind::Hls,
            None,
            crate::platform::test_download_directory().into(),
        )
    }

    #[test]
    fn validates_names_and_paths() {
        let mut model = model();
        assert_eq!(model.filename, "master.ts");
        assert_eq!(
            Path::new(&model.validate().unwrap()),
            Path::new(&model.folder).join("master.ts")
        );
        for invalid in ["", ".", "..", "a/b", "a\\b"] {
            model.filename = invalid.into();
            assert!(!filename_valid(invalid));
            assert!(model.validate().is_err());
        }
        let folder = Path::new(&model.folder);
        let root = folder.ancestors().last().unwrap();
        assert_eq!(
            Path::new(&join_path(root.to_str().unwrap(), "file").unwrap()),
            root.join("file")
        );
    }

    #[test]
    fn browser_suggestions_follow_platform_rules_and_preserve_edits() {
        let mut model = OfferModel::new(
            BrowserOffer {
                offer_id: 4,
                url: "https://example.invalid/video.mp4".into(),
                filename: "Indian Winter Struggles | HardToonz 1440p.mp4".into(),
                ..BrowserOffer::default()
            },
            0,
            BrowserMediaKind::Video,
            None,
            crate::platform::test_download_directory().into(),
        );
        let expected = if cfg!(windows) {
            "Indian Winter Struggles - HardToonz 1440p.mp4"
        } else {
            "Indian Winter Struggles | HardToonz 1440p.mp4"
        };
        assert_eq!(model.filename, expected);
        assert_eq!(
            Path::new(&model.validate().unwrap()),
            Path::new(&model.folder).join(expected)
        );
        model.apply_suggested_filename("new | title.mp4");
        assert_eq!(
            model.filename,
            if cfg!(windows) {
                "new - title.mp4"
            } else {
                "new | title.mp4"
            }
        );
        assert!(model.auto_filename());

        model.edit_filename("my | title.mp4".into());
        model.apply_suggested_filename("ignored.mp4");
        assert_eq!(model.filename, "my | title.mp4");
        assert!(!model.auto_filename());
        assert_eq!(model.validate().is_err(), cfg!(windows));
    }

    #[test]
    fn duplicate_enters_existing_download_progress() {
        let mut model = model();
        assert!(model.confirm_started(
            AddOutcome {
                result: IpcResult::Rejected,
                id: 9,
            },
            "/tmp/master.ts".into()
        ));
        assert!(model.duplicate);
        assert_eq!(model.download_id, 9);
        assert_eq!(model.phase, OfferPhase::Progress);
        assert!(!model.should_dismiss_on_close());
    }

    #[test]
    fn confirmation_failure_keeps_review_and_explains_recovery() {
        let mut model = model();
        assert!(!model.confirm_started(
            AddOutcome {
                result: IpcResult::Error,
                id: 0,
            },
            "/tmp/master.ts".into()
        ));
        assert_eq!(model.phase, OfferPhase::Review);
        assert!(model.error.as_deref().unwrap().contains("daemon"));
        assert!(model.error.as_deref().unwrap().contains("daemon log"));
    }

    #[test]
    fn rich_metrics_override_legacy_progress() {
        let mut model = model();
        model.download_id = 7;
        model.apply_legacy_progress(BrowserProgress {
            download_id: 7,
            bytes_received: 10,
            total_bytes: 100,
            progress: 0.1,
            status: "ACTIVE".into(),
            dest_path: "/tmp/file.ts".into(),
            ..BrowserProgress::default()
        });
        model.apply_rich_progress(EventProgressV2 {
            download_id: 7,
            bytes_received: 50,
            total_bytes: 100,
            speed_bps: 25,
            eta_seconds: 2,
            progress: 0.5,
            status: "DONE".into(),
            ..EventProgressV2::default()
        });
        assert_eq!(model.bytes_received(), 50);
        assert_eq!(model.speed_bps(), 25);
        assert_eq!(model.eta_seconds(), 2);
        assert!(model.is_done());
        assert_eq!(model.filename, "file.ts");
    }

    #[test]
    fn unsupported_tracks_do_not_become_choices() {
        let tracks = vec![
            OfferTrack {
                id: "v0.100".into(),
                label: "720p".into(),
                supported: false,
                ..OfferTrack::default()
            },
            OfferTrack {
                id: "v1.200".into(),
                label: "1080p".into(),
                supported: true,
                ..OfferTrack::default()
            },
        ];
        let choices = track_choices(&tracks, Some("Automatic"));
        assert_eq!(choices.len(), 2);
        assert_eq!(choices[1].id, "v1.200");
    }
}
