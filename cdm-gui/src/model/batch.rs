//! Batch URL parsing and validation for the desktop Add flow.

use super::{DraftError, is_http_url};
use crate::ipc::MAX_URL_LEN;
use std::{
    collections::{HashMap, HashSet},
    net::Ipv6Addr,
    path::Path,
};

const MAX_BATCH_URLS: usize = 500;
const MAX_BATCH_LINES: usize = 5000;
pub(crate) const MAX_BATCH_TEXT_BYTES: usize = 1024 * 1024;
pub(crate) const MAX_BROWSER_BATCH_BYTES: usize = 512 * 1024;

#[derive(Clone, Copy, Default)]
pub(crate) enum LinkKind {
    #[default]
    All,
    Videos,
    Archives,
    Documents,
    Images,
}

impl LinkKind {
    pub(crate) const CHOICES: [(Self, &str); 5] = [
        (Self::All, "All"),
        (Self::Videos, "Videos"),
        (Self::Archives, "Archives"),
        (Self::Documents, "Documents"),
        (Self::Images, "Images"),
    ];

    fn extensions(self) -> &'static [&'static str] {
        match self {
            Self::All => &[],
            Self::Videos => &[
                "mp4", "webm", "mkv", "mov", "avi", "m4v", "mpg", "mpeg", "m3u8", "mpd",
            ][..],
            Self::Archives => &["zip", "7z", "rar", "tar", "gz", "bz2", "xz", "zst", "tgz"],
            Self::Documents => &[
                "pdf", "txt", "doc", "docx", "odt", "rtf", "epub", "xls", "xlsx", "csv", "ppt",
                "pptx", "ods", "odp",
            ],
            Self::Images => &[
                "jpg", "jpeg", "png", "gif", "webp", "svg", "avif", "bmp", "ico", "tiff", "heic",
            ],
        }
    }

    fn matches(self, url: &str, hints: Option<&LinkHints>) -> bool {
        if matches!(self, Self::All) {
            return true;
        }
        let path = url
            .split(['?', '#'])
            .next()
            .and_then(|url| url.split_once("://"))
            .and_then(|(_, tail)| tail.find('/').map(|start| &tail[start..]))
            .unwrap_or("");
        let path_ext = path
            .rsplit('/')
            .next()
            .and_then(|name| name.rsplit_once('.'))
            .map(|(_, ext)| ext);
        let empty = LinkHints::default();
        let hints = hints.unwrap_or(&empty);
        let download_ext = hints.download.rsplit_once('.').map(|(_, ext)| ext);
        let tokens = hints
            .badge
            .split(|c: char| !c.is_alphanumeric())
            .chain(hints.label.split(|c: char| !c.is_alphanumeric()));
        for token in path_ext.into_iter().chain(download_ext).chain(tokens) {
            if Self::CHOICES.iter().any(|(kind, _)| {
                kind.extensions()
                    .iter()
                    .any(|ext| token.eq_ignore_ascii_case(ext))
            }) {
                return self
                    .extensions()
                    .iter()
                    .any(|ext| token.eq_ignore_ascii_case(ext));
            }
        }
        matches!(self, Self::Documents)
            && (path.ends_with("/mod/resource/view.php") || path.contains("/pluginfile.php/"))
    }
}

#[derive(Clone, Default)]
struct LinkHints {
    label: String,
    download: String,
    badge: String,
}

#[derive(Default)]
pub(crate) struct BrowserBatch {
    urls: Vec<String>,
    truncated: bool,
    hints: HashMap<String, LinkHints>,
    kind: LinkKind,
    search: String,
    excluded: HashSet<String>,
}

impl BrowserBatch {
    pub(crate) fn parse(bytes: &[u8]) -> Option<Self> {
        if bytes.len() > MAX_BROWSER_BATCH_BYTES {
            return None;
        }
        let value: serde_json::Value = serde_json::from_slice(bytes).ok()?;
        let urls = value.get("urls")?.as_array()?;
        let truncated = value.get("truncated")?.as_bool()?;
        if urls.is_empty() || urls.len() > MAX_BATCH_URLS {
            return None;
        }
        let mut seen = HashSet::new();
        let mut links = Vec::with_capacity(urls.len());
        let mut hints = HashMap::new();
        for entry in urls {
            let url = entry.as_str().or_else(|| entry.get("url")?.as_str())?;
            if !is_http_url(url)
                || url.len() >= MAX_URL_LEN
                || url
                    .split_once('#')
                    .is_some_and(|(_, fragment)| fragment.is_empty())
                || url
                    .split_once("://")?
                    .1
                    .split(['/', '?', '#'])
                    .next()?
                    .contains('@')
            {
                return None;
            }
            if seen.insert(url) {
                if entry.is_object() {
                    let field = |key: &str| {
                        entry
                            .get(key)
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .chars()
                            .take(120)
                            .collect()
                    };
                    hints.insert(
                        url.to_owned(),
                        LinkHints {
                            label: field("label"),
                            badge: field("badge"),
                            download: field("download"),
                        },
                    );
                }
                links.push(url.to_owned());
            }
        }
        Some(Self {
            hints,
            urls: links,
            truncated,
            ..Default::default()
        })
    }

    pub(crate) fn label(&self, url: &str) -> String {
        if let Some(h) = self.hints.get(url)
            && let Some(label) = [&h.label, &h.download, &h.badge]
                .into_iter()
                .find(|s| !s.is_empty())
        {
            return format!("{label} · {url}");
        }
        url.to_owned()
    }

    pub(crate) fn truncated(&self) -> bool {
        self.truncated
    }

    pub(crate) fn filter(&mut self, kind: LinkKind, search: &str) {
        self.kind = kind;
        self.search = search.trim().to_lowercase();
    }

    pub(crate) fn matching(&self) -> impl Iterator<Item = &str> {
        self.urls.iter().map(String::as_str).filter(|url| {
            self.kind.matches(url, self.hints.get(*url))
                && (self.search.is_empty() || url.to_lowercase().contains(&self.search))
        })
    }

    pub(crate) fn selected(&self) -> impl Iterator<Item = &str> {
        self.matching().filter(|url| self.is_selected(url))
    }

    pub(crate) fn is_selected(&self, url: &str) -> bool {
        !self.excluded.contains(url)
    }

    pub(crate) fn set_selected(&mut self, url: &str, selected: bool) {
        if selected {
            self.excluded.remove(url);
        } else {
            self.excluded.insert(url.to_owned());
        }
    }
}

pub(crate) struct BatchAddDraft {
    folder: String,
    preview: BatchPreview,
}

impl BatchAddDraft {
    pub(crate) fn new(folder: String) -> Self {
        Self {
            folder,
            preview: BatchPreview::default(),
        }
    }

    pub(crate) fn set_text(&mut self, text: &str) {
        self.preview = BatchPreview::parse(text);
    }

    pub(crate) fn folder(&self) -> &str {
        &self.folder
    }

    pub(crate) fn set_folder(&mut self, folder: String) {
        self.folder = folder;
    }

    pub(crate) fn folder_error(&self) -> Option<DraftError> {
        if self.folder.trim().is_empty() {
            return Some(DraftError::MissingFolder);
        }
        if crate::platform::validate_download_path(Path::new(&self.folder)).is_err() {
            return Some(DraftError::InvalidFolder);
        }
        None
    }

    pub(crate) fn preview(&self) -> &BatchPreview {
        &self.preview
    }
}

#[derive(Default)]
pub(crate) struct BatchPreview {
    urls: Vec<String>,
    notes: Vec<String>,
    invalid_lines: usize,
    duplicates: usize,
}

impl BatchPreview {
    fn parse(text: &str) -> Self {
        let mut preview = Self::default();
        if text.len() > MAX_BATCH_TEXT_BYTES {
            preview
                .notes
                .push("Use a URL list no larger than 1 MiB.".into());
            return preview;
        }

        if text.lines().nth(MAX_BATCH_LINES).is_some() {
            preview
                .notes
                .push("Use a URL list with at most 5,000 lines.".into());
            return preview;
        }
        let mut seen = HashSet::new();
        let mut remaining = MAX_BATCH_URLS;
        let text = text.strip_prefix('\u{feff}').unwrap_or(text);
        for (ix, line) in text.lines().enumerate() {
            let line = line.trim();
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            match expand(line, remaining) {
                Ok(urls) => {
                    remaining -= urls.len();
                    let mut duplicates = 0;
                    for url in urls {
                        if seen.insert(url.clone()) {
                            preview.urls.push(url);
                        } else {
                            duplicates += 1;
                        }
                    }
                    if duplicates > 0 {
                        preview.duplicates += duplicates;
                        preview.notes.push(format!(
                            "Line {} — {duplicates} duplicate URL(s) skipped.",
                            ix + 1
                        ));
                    }
                }
                Err(error) => {
                    preview.invalid_lines += 1;
                    preview.notes.push(format!("Line {} — {error}", ix + 1));
                }
            }
        }
        preview
    }

    pub(crate) fn urls(&self) -> &[String] {
        &self.urls
    }

    pub(crate) fn notes(&self) -> &[String] {
        &self.notes
    }

    pub(crate) fn invalid_lines(&self) -> usize {
        self.invalid_lines
    }

    pub(crate) fn duplicates(&self) -> usize {
        self.duplicates
    }
}

const INVALID_RANGE: &str = "Use an ascending range such as [01-20] or [a-e].";
const EXPANSION_LIMIT: &str = "This line would exceed the 500 URL limit for one batch.";

enum Range {
    Number { start: u64, end: u64, width: usize },
    Letter { start: u8, end: u8 },
}

impl Range {
    fn parse(text: &str) -> Result<Self, &'static str> {
        let (start, end) = text.split_once('-').ok_or(INVALID_RANGE)?;
        let digits = |value: &str| !value.is_empty() && value.bytes().all(|b| b.is_ascii_digit());
        if digits(start) && digits(end) {
            let width = if [start, end]
                .iter()
                .any(|s| s.len() > 1 && s.starts_with('0'))
            {
                start.len().max(end.len())
            } else {
                0
            };
            let start = start.parse().map_err(|_| INVALID_RANGE)?;
            let end = end.parse().map_err(|_| INVALID_RANGE)?;
            if start <= end {
                return Ok(Self::Number { start, end, width });
            }
        } else if let ([start], [end]) = (start.as_bytes(), end.as_bytes())
            && start <= end
            && ((start.is_ascii_lowercase() && end.is_ascii_lowercase())
                || (start.is_ascii_uppercase() && end.is_ascii_uppercase()))
        {
            return Ok(Self::Letter {
                start: *start,
                end: *end,
            });
        }
        Err(INVALID_RANGE)
    }

    fn count(&self) -> u64 {
        match *self {
            Self::Number { start, end, .. } => (end - start).saturating_add(1),
            Self::Letter { start, end } => u64::from(end - start) + 1,
        }
    }

    fn value(&self, offset: u64) -> String {
        match *self {
            Self::Number { start, width, .. } => format!("{:0width$}", start + offset),
            Self::Letter { start, .. } => char::from(start + offset as u8).to_string(),
        }
    }
}

fn expand(line: &str, remaining: usize) -> Result<Vec<String>, &'static str> {
    if !is_http_url(line) {
        return Err(DraftError::InvalidUrl.message());
    }
    if line.len() >= MAX_URL_LEN {
        return Err("The URL or pattern is too long.");
    }

    let mut urls = vec![String::new()];
    let mut rest = line;
    let after_scheme = line.split_once("://").expect("validated HTTP URL").1;
    let authority_end = line.len() - after_scheme.len()
        + after_scheme
            .find(['/', '?', '#'])
            .unwrap_or(after_scheme.len());
    while let Some(ix) = rest.find(['[', ']']) {
        let (prefix, bracket) = rest.split_at(ix);
        let pattern = bracket.strip_prefix('[').ok_or(INVALID_RANGE)?;
        let (pattern, suffix) = pattern.split_once(']').ok_or(INVALID_RANGE)?;
        if line.len() - bracket.len() < authority_end && pattern.parse::<Ipv6Addr>().is_ok() {
            let literal = &rest[..rest.len() - suffix.len()];
            for url in &mut urls {
                url.push_str(literal);
            }
        } else {
            let range = Range::parse(pattern)?;
            if range.count() > (remaining / urls.len()) as u64 {
                return Err(EXPANSION_LIMIT);
            }
            let values: Vec<_> = (0..range.count())
                .map(|offset| range.value(offset))
                .collect();
            urls = urls
                .into_iter()
                .flat_map(|url| {
                    values
                        .iter()
                        .map(move |value| format!("{url}{prefix}{value}"))
                })
                .collect();
        }
        rest = suffix;
    }
    if urls.len() > remaining {
        return Err(EXPANSION_LIMIT);
    }
    for url in &mut urls {
        url.push_str(rest);
        if url.len() >= MAX_URL_LEN {
            return Err("The expanded URL is too long.");
        }
    }
    Ok(urls)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn expands_numeric_padded_and_alphabetic_ranges() {
        for (pattern, expected) in [
            ("[9-11]", vec!["9", "10", "11"]),
            ("[08-10]", vec!["08", "09", "10"]),
            ("[a-c]", vec!["a", "b", "c"]),
            ("[X-Z]", vec!["X", "Y", "Z"]),
            ("[a-b][01-02]", vec!["a01", "a02", "b01", "b02"]),
            ("[9-9]", vec!["9"]),
        ] {
            let source = format!("https://example.com/part_{pattern}.zip");
            let urls = expand(&source, MAX_BATCH_URLS).unwrap();
            assert_eq!(
                urls,
                expected
                    .iter()
                    .map(|part| { format!("https://example.com/part_{part}.zip") })
                    .collect::<Vec<_>>()
            );
        }
    }

    #[test]
    fn ignores_comments_and_blank_lines_and_deduplicates_in_order() {
        let preview = BatchPreview::parse(
            "\u{feff}# comment\r\n\n https://example.com/[01-02] \r\nhttps://example.com/01\nhttps://[::1]/next",
        );
        assert_eq!(
            preview.urls(),
            [
                "https://example.com/01",
                "https://example.com/02",
                "https://[::1]/next"
            ]
        );
        assert_eq!(preview.duplicates(), 1);
        assert!(preview.notes()[0].starts_with("Line 4"));
    }

    #[test]
    fn reports_invalid_lines_next_to_valid_entries() {
        let preview =
            BatchPreview::parse("https://example.com/a\nnot-a-url\nhttps://example.com/[9-1]");
        assert_eq!(preview.urls(), ["https://example.com/a"]);
        assert_eq!(preview.invalid_lines(), 2);
        assert!(preview.notes()[0].starts_with("Line 2"));
        assert!(preview.notes()[1].starts_with("Line 3"));
        for pattern in [
            "[z-a]", "[A-b]", "[1-b]", "[a-]", "[a-b", "a-b]", "[-1-3]", "[[1-2]]",
        ] {
            let url = format!("https://example.com/{pattern}");
            assert_eq!(expand(&url, MAX_BATCH_URLS), Err(INVALID_RANGE));
        }
    }

    #[test]
    fn caps_single_ranges_cartesian_products_and_total_candidates() {
        for pattern in ["[0-500]", "[0-18446744073709551615]", "[a-z][A-Z]"] {
            let url = format!("https://example.com/{pattern}");
            assert_eq!(expand(&url, MAX_BATCH_URLS), Err(EXPANSION_LIMIT));
        }
        let preview = BatchPreview::parse(
            "https://example.com/[1-499]\nhttps://example.com/[500-501]\nhttps://example.com/500",
        );
        assert_eq!(preview.urls().len(), MAX_BATCH_URLS);
        assert_eq!(preview.invalid_lines(), 1);
        assert!(preview.notes()[0].contains(EXPANSION_LIMIT));
    }
}

#[cfg(test)]
mod moodle_tests {
    use super::*;
    #[test]
    fn indirect_type_uses_hints_before_resource_fallback() {
        let hints = LinkHints {
            badge: "PDF".into(),
            ..Default::default()
        };
        assert!(LinkKind::Documents.matches("https://school/download?id=3", Some(&hints)));
        let video = LinkHints {
            download: "lecture.MP4".into(),
            ..Default::default()
        };
        let url = "https://school/pluginfile.php/123";
        assert!(LinkKind::Videos.matches(url, Some(&video)));
        assert!(!LinkKind::Documents.matches(url, Some(&video)));
        assert!(LinkKind::Documents.matches(url, None));
    }

    #[test]
    fn document_filter_excludes_navigation() {
        let mut batch = BrowserBatch::parse(br#"{"urls":[{"url":"https://school/mod/resource/view.php?id=3","badge":"PDF"},"https://school/course/view.php","https://school/my/courses.php"],"truncated":false}"#).unwrap();
        batch.filter(LinkKind::Documents, "");
        assert_eq!(
            batch.matching().collect::<Vec<_>>(),
            ["https://school/mod/resource/view.php?id=3"]
        );
    }
}
