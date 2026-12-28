//! Decimal byte and rate display shared by the queue, forms and storage.

pub(in crate::ui) const UNAVAILABLE: &str = "—";

pub(crate) fn bytes(bytes: u64) -> String {
    const UNITS: [&str; 4] = ["B", "KB", "MB", "GB"];
    if bytes < 1_000 {
        return format!("{bytes} B");
    }

    let bytes = u128::from(bytes);
    let mut scale = 1_000;
    for (index, unit) in UNITS.into_iter().enumerate().skip(1) {
        let whole = (bytes + scale / 2) / scale;
        if whole >= 1_000 && index + 1 < UNITS.len() {
            scale *= 1_000;
            continue;
        }
        if bytes < 10 * scale {
            let tenths = (bytes * 10 + scale / 2) / scale;
            if tenths < 100 {
                return format!("{}.{:01} {unit}", tenths / 10, tenths % 10);
            }
        }
        return format!("{whole} {unit}");
    }
    unreachable!("the final display unit cannot promote");
}

pub(crate) fn rate(bytes_per_second: u64) -> String {
    format!("{}/s", bytes(bytes_per_second))
}

pub(crate) fn eta(seconds: u64) -> String {
    if seconds >= 86_400 {
        format!("{}d {}h", seconds / 86_400, seconds / 3_600 % 24)
    } else if seconds >= 3_600 {
        format!("{}h {}m", seconds / 3_600, seconds / 60 % 60)
    } else if seconds >= 60 {
        format!("{}m {}s", seconds / 60, seconds % 60)
    } else {
        format!("{seconds}s")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn uses_decimal_units_and_promotes_rounded_boundaries() {
        for (value, expected) in [
            (0, "0 B/s"),
            (999, "999 B/s"),
            (1_000, "1.0 KB/s"),
            (8_400, "8.4 KB/s"),
            (9_999, "10 KB/s"),
            (640_000, "640 KB/s"),
            (999_499, "999 KB/s"),
            (999_500, "1.0 MB/s"),
            (1_000_000, "1.0 MB/s"),
            (999_500_000, "1.0 GB/s"),
        ] {
            assert_eq!(rate(value), expected);
        }
        assert_eq!(bytes(1_000_000), "1.0 MB");
        assert_eq!(eta(192), "3m 12s");
    }
}
