const MAX_COMPONENT_UTF16: usize = 255;
const MAX_FILENAME_BYTES: usize = 511;

pub(super) fn has_drive_root(text: &str) -> bool {
    matches!(
        text.as_bytes(),
        [b'A'..=b'Z' | b'a'..=b'z', b':', b'/' | b'\\', ..]
    )
}

pub(super) fn validate_path_form(text: &str) -> Result<(), String> {
    if !has_drive_root(text) {
        return Err("Choose an absolute download path on a local drive.".into());
    }
    let remainder = &text[3..];
    if remainder.is_empty() {
        return Ok(());
    }
    let parts = remainder
        .strip_suffix(['/', '\\'])
        .unwrap_or(remainder)
        .split(['/', '\\']);
    for component in parts {
        if component.is_empty()
            || component.ends_with(['.', ' '])
            || component.encode_utf16().count() > MAX_COMPONENT_UTF16
            || component.chars().any(forbidden_filename_char)
            || reserved_filename(component)
        {
            return Err("The download path contains an invalid Windows path component.".into());
        }
    }
    Ok(())
}

pub(super) fn sanitize_suggested_filename(filename: &str) -> String {
    let extension_start = filename.rfind('.').filter(|dot| *dot + 1 < filename.len());
    let mut cleaned = String::with_capacity(filename.len());
    let mut replacement_pending = false;
    for (index, ch) in filename.char_indices() {
        if forbidden_filename_char(ch) {
            replacement_pending = true;
            continue;
        }
        if replacement_pending
            && ch != '-'
            && !cleaned.ends_with('-')
            && (Some(index) != extension_start || cleaned.is_empty())
        {
            cleaned.push('-');
        }
        cleaned.push(ch);
        replacement_pending = false;
    }
    if replacement_pending && !cleaned.ends_with('-') {
        cleaned.push('-');
    }
    let filename = fit_filename(cleaned.trim_end_matches(['.', ' ']));
    if filename.is_empty() {
        "download".into()
    } else if reserved_filename(&filename) {
        fit_filename(&format!("_{filename}"))
    } else {
        filename
    }
}

fn forbidden_filename_char(ch: char) -> bool {
    ch < ' ' || "<>:\"/\\|?*".contains(ch)
}

fn reserved_filename(filename: &str) -> bool {
    // Match the daemon's Windows file reservation rules, including names with an extension.
    let stem = filename
        .split('.')
        .next()
        .unwrap_or_default()
        .trim_end_matches(' ');
    let stem = stem.to_ascii_uppercase();
    matches!(
        stem.as_str(),
        "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$"
    ) || stem
        .strip_prefix("COM")
        .or_else(|| stem.strip_prefix("LPT"))
        .is_some_and(|digit| {
            matches!(
                digit,
                "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "¹" | "²" | "³"
            )
        })
}

fn fit_filename(filename: &str) -> String {
    if filename.len() <= MAX_FILENAME_BYTES
        && filename.encode_utf16().count() <= MAX_COMPONENT_UTF16
    {
        return filename.into();
    }

    let (stem, extension) = match filename.rfind('.') {
        Some(dot) if dot > 0 => filename.split_at(dot),
        _ => (filename, ""),
    };
    // The first stem character may be the prefix already added to a reserved name.
    let first = stem.chars().next().unwrap_or('_');
    let extension = if extension.len() + first.len_utf8() <= MAX_FILENAME_BYTES
        && extension.encode_utf16().count() + first.len_utf16() <= MAX_COMPONENT_UTF16
    {
        extension
    } else {
        ""
    };
    let byte_limit = MAX_FILENAME_BYTES - extension.len();
    let unit_limit = MAX_COMPONENT_UTF16 - extension.encode_utf16().count();
    let mut bytes = 0;
    let mut units = 0;
    for ch in stem.chars() {
        if bytes + ch.len_utf8() > byte_limit || units + ch.len_utf16() > unit_limit {
            break;
        }
        bytes += ch.len_utf8();
        units += ch.len_utf16();
    }
    let stem = &stem[..bytes];
    if extension.is_empty() {
        stem.trim_end_matches(['.', ' ']).into()
    } else {
        format!("{stem}{extension}")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sanitizes_windows_suggestions_into_valid_path_components() {
        for (suggestion, expected) in [
            (
                "Indian Winter Struggles | HardToonz 1440p.mp4",
                "Indian Winter Struggles - HardToonz 1440p.mp4",
            ),
            ("বাংলা 🎥: clip?.mp4", "বাংলা 🎥- clip.mp4"),
            ("part<1>/part\\2:\"a\"|?*.mp4", "part-1-part-2-a.mp4"),
            ("a?-b-|c--d-.mp4", "a-b-c--d-.mp4"),
            ("notes.txt. ", "notes.txt"),
            ("nUl .tar.gz", "_nUl .tar.gz"),
            ("COM¹.mp4", "_COM¹.mp4"),
            ("CONOUT$.txt", "_CONOUT$.txt"),
            (".. ", "download"),
            ("already valid.mp4", "already valid.mp4"),
        ] {
            let filename = sanitize_suggested_filename(suggestion);
            assert_eq!(filename, expected);
            assert!(validate_path_form(&format!("C:\\Downloads\\{filename}")).is_ok());
        }
    }

    #[test]
    fn keeps_extensions_when_prefixing_reserved_names_at_the_length_limits() {
        let padded = format!("CON{}.mp4", " ".repeat(248));
        assert_eq!(padded.encode_utf16().count(), MAX_COMPONENT_UTF16);
        let multibyte = format!("COM¹.{}.mp4", "界".repeat(167));
        assert_eq!(multibyte.len(), MAX_FILENAME_BYTES);
        let long_extension = format!("{}xyz", "界".repeat(168));
        let long_extension_name = format!("CON.{long_extension}");
        assert_eq!(long_extension_name.len(), MAX_FILENAME_BYTES);

        for (suggestion, expected) in [
            (padded, format!("_CON{}.mp4", " ".repeat(247))),
            (multibyte, format!("_COM¹.{}.mp4", "界".repeat(166))),
            (long_extension_name, format!("_CO.{long_extension}")),
        ] {
            let path = |name: &str| format!("C:\\Downloads\\{name}");
            assert!(validate_path_form(&path(&suggestion)).is_err());
            let filename = sanitize_suggested_filename(&suggestion);
            assert_eq!(filename, expected);
            assert!(filename.len() <= MAX_FILENAME_BYTES);
            assert!(validate_path_form(&path(&filename)).is_ok());
        }
    }

    #[test]
    fn truncates_suggestions_at_character_boundaries_and_keeps_the_extension() {
        for (character, count) in [('a', 251), ('界', 169), ('🎥', 125)] {
            let stem = character.to_string();
            let filename = sanitize_suggested_filename(&format!("{}.mp4", stem.repeat(300)));
            assert_eq!(filename, format!("{}.mp4", stem.repeat(count)));
            assert!(validate_path_form(&format!("C:\\Downloads\\{filename}")).is_ok());
        }
    }
}
