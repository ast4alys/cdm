use super::is_http_url;
use crate::ipc::MAX_URL_LEN;

#[derive(Default)]
pub(crate) struct ClipboardUrls {
    last_url: Option<String>,
}

impl ClipboardUrls {
    pub(crate) fn observe(&mut self, text: Option<&str>) -> Option<String> {
        let url = text?.trim();
        if url.len() >= MAX_URL_LEN || !is_http_url(url) || self.last_url.as_deref() == Some(url) {
            return None;
        }
        self.last_url = Some(url.to_owned());
        Some(url.to_owned())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn offers_a_single_supported_url_within_the_ipc_limit() {
        let mut urls = ClipboardUrls::default();
        for invalid in [
            None,
            Some(""),
            Some("ordinary text"),
            Some("ftp://example.test/file"),
            Some("https:///file"),
            Some("https://example.test/file\nhttps://example.test/other"),
            Some("https://example.test/a b"),
        ] {
            assert_eq!(urls.observe(invalid), None);
        }
        let overlong = format!("https://example.test/{}", "a".repeat(MAX_URL_LEN));
        assert_eq!(urls.observe(Some(&overlong)), None);
        assert_eq!(
            urls.observe(Some("  https://example.test/file?download=1\n"))
                .as_deref(),
            Some("https://example.test/file?download=1")
        );
    }

    #[test]
    fn repeated_polls_and_invalid_text_do_not_reoffer_the_last_url() {
        let mut urls = ClipboardUrls::default();
        let first = "https://example.test/file";
        let second = "http://example.test/other";
        assert_eq!(urls.observe(Some(first)).as_deref(), Some(first));
        assert_eq!(urls.observe(Some(first)), None);
        assert_eq!(urls.observe(None), None);
        assert_eq!(urls.observe(Some("text")), None);
        assert_eq!(urls.observe(Some(first)), None);
        assert_eq!(urls.observe(Some(second)).as_deref(), Some(second));
        assert_eq!(urls.observe(Some(first)).as_deref(), Some(first));
    }
}
