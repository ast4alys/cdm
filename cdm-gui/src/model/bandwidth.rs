//! Bandwidth form state and its conversion to the daemon's integer byte rate.

use crate::config_schema::THROTTLE_MAX_SPEED_BYTES_PER_SEC;

pub(crate) const MAX_SPEED_LIMIT: u64 = THROTTLE_MAX_SPEED_BYTES_PER_SEC.max as u64;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SpeedUnit {
    Bytes,
    Kilobytes,
    Megabytes,
}

impl SpeedUnit {
    pub(crate) const ALL: [Self; 3] = [Self::Bytes, Self::Kilobytes, Self::Megabytes];

    pub(crate) fn label(self) -> &'static str {
        match self {
            Self::Bytes => "B/s",
            Self::Kilobytes => "KB/s",
            Self::Megabytes => "MB/s",
        }
    }

    pub(crate) fn index(self) -> usize {
        self as usize
    }

    fn multiplier(self) -> u64 {
        match self {
            Self::Bytes => 1,
            Self::Kilobytes => 1024,
            Self::Megabytes => 1024 * 1024,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SpeedLimitError {
    InvalidAmount,
    TooLow,
    TooHigh,
    JobTooHigh,
}

impl SpeedLimitError {
    pub(crate) fn message(self) -> &'static str {
        match self {
            Self::InvalidAmount => "Enter a positive number, such as 1.5.",
            Self::TooLow => "Enter a speed of at least 1 B/s.",
            Self::JobTooHigh => "Enter a speed of at most 9223372036854775807 B/s.",
            Self::TooHigh => "Enter a speed of at most 1,000,000,000 B/s.",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct BandwidthLimit {
    pub(crate) enabled: bool,
    pub(crate) amount: String,
    pub(crate) unit: SpeedUnit,
}

impl Default for BandwidthLimit {
    fn default() -> Self {
        Self {
            enabled: false,
            amount: "5".to_string(),
            unit: SpeedUnit::Megabytes,
        }
    }
}

impl BandwidthLimit {
    pub(crate) fn from_bytes(bytes: u64) -> Self {
        if bytes == 0 {
            return Self::default();
        }

        // Use the largest unit that represents this rate exactly with up to
        // two decimals, so a settings round trip never changes the limit.
        let scaled = u128::from(bytes) * 100;
        let unit = SpeedUnit::ALL
            .into_iter()
            .rev()
            .find(|unit| {
                bytes >= unit.multiplier() && scaled.is_multiple_of(u128::from(unit.multiplier()))
            })
            .unwrap_or(SpeedUnit::Bytes);
        let amount = scaled / u128::from(unit.multiplier());
        let whole = amount / 100;
        let fraction = amount % 100;
        let amount = match fraction {
            0 => whole.to_string(),
            fraction if fraction.is_multiple_of(10) => format!("{whole}.{}", fraction / 10),
            fraction => format!("{whole}.{fraction:02}"),
        };
        Self {
            enabled: true,
            amount,
            unit,
        }
    }

    pub(crate) fn bytes_per_sec(&self) -> Result<u64, SpeedLimitError> {
        self.bytes_per_sec_with_max(MAX_SPEED_LIMIT)
    }

    pub(crate) fn bytes_per_sec_with_max(&self, max: u64) -> Result<u64, SpeedLimitError> {
        let job = max == i64::MAX as u64;
        if !job && !self.enabled {
            return Ok(0);
        }
        let amount = self.amount.trim_matches(speed_space);
        if job && amount.is_empty() {
            return Ok(0);
        }
        if !amount
            .bytes()
            .all(|byte| byte.is_ascii_digit() || byte == b'.')
        {
            return Err(SpeedLimitError::InvalidAmount);
        }
        match parse_speed_limit(&format!("{amount} {}", self.unit.label()), max)? {
            0 if !job => Err(SpeedLimitError::TooLow),
            bytes => Ok(bytes),
        }
    }
}

fn speed_space(ch: char) -> bool {
    matches!(ch, ' ' | '\t'..='\r')
}

// Keep the TOML and Rust input implementations in sync through the shared
// tests/fixtures/speed_limits.txt cases.
fn parse_speed_limit(input: &str, max: u64) -> Result<u64, SpeedLimitError> {
    let input = input.trim_matches(speed_space);
    if input.eq_ignore_ascii_case("unlimited") {
        return Ok(0);
    }
    let unit_start = input
        .find(|ch: char| !(ch.is_ascii_digit() || ch == '.'))
        .unwrap_or(input.len());
    let (amount, unit) = input.split_at(unit_start);
    let unit = unit.trim_start_matches(speed_space);
    let multiplier = match unit.to_ascii_lowercase().as_str() {
        "" if !amount.contains('.') => 1,
        "b/s" => 1,
        "kb/s" | "kib/s" => 1024,
        "mb/s" | "mib/s" => 1024 * 1024,
        "gb/s" => 1024 * 1024 * 1024,
        "mbps" => 1_000_000 / 8,
        _ => return Err(SpeedLimitError::InvalidAmount),
    };

    let (whole, fraction) = match amount.split_once('.') {
        Some((whole, fraction))
            if !fraction.is_empty() && fraction.bytes().all(|byte| byte.is_ascii_digit()) =>
        {
            (whole, fraction)
        }
        Some(_) => return Err(SpeedLimitError::InvalidAmount),
        None if amount.is_empty() => return Err(SpeedLimitError::InvalidAmount),
        None => (amount, ""),
    };

    let too_high = if max == MAX_SPEED_LIMIT {
        SpeedLimitError::TooHigh
    } else {
        SpeedLimitError::JobTooHigh
    };
    let mut bytes = 0u128;
    for digit in whole.bytes() {
        bytes = bytes * 10 + u128::from(digit - b'0');
        if bytes > u128::from(max) {
            return Err(too_high);
        }
    }

    // Long multiplication preserves the floor and detects sub-byte precision
    // without floating-point rounding near the cap.
    let mut carry = 0;
    let mut remainder = false;
    for digit in fraction.bytes().rev() {
        let product = u64::from(digit - b'0') * multiplier + carry;
        remainder |= product % 10 != 0;
        carry = product / 10;
    }
    let bytes = bytes * u128::from(multiplier) + u128::from(carry);
    if bytes > u128::from(max) || (remainder && bytes == u128::from(max)) {
        return Err(too_high);
    }
    if bytes == 0 && remainder {
        return Err(SpeedLimitError::TooLow);
    }
    Ok(bytes as u64)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn job_caps_round_trip_in_the_largest_exact_unit() {
        for (bytes, amount, unit) in [
            (123, "123", SpeedUnit::Bytes),
            (512000, "500", SpeedUnit::Kilobytes),
            (2097152, "2", SpeedUnit::Megabytes),
            (i64::MAX as u64, "9223372036854775807", SpeedUnit::Bytes),
        ] {
            let limit = BandwidthLimit::from_bytes(bytes);
            assert_eq!((&*limit.amount, limit.unit), (amount, unit));
            assert_eq!(limit.bytes_per_sec_with_max(i64::MAX as u64), Ok(bytes));
        }
    }

    #[test]
    fn speed_strings_match_the_toml_contract() {
        for line in include_str!("../../../tests/fixtures/speed_limits.txt").lines() {
            let (input, expected) = line.split_once('|').unwrap();
            let (bytes, canonical) = expected.split_once('|').unwrap();
            if bytes == "-" {
                assert!(
                    parse_speed_limit(input, MAX_SPEED_LIMIT).is_err(),
                    "{input:?}"
                );
                continue;
            }

            let bytes = bytes.parse::<u64>().unwrap();
            assert_eq!(
                parse_speed_limit(input, MAX_SPEED_LIMIT),
                Ok(bytes),
                "{input:?}"
            );
            let state = BandwidthLimit::from_bytes(bytes);
            assert_eq!(state.bytes_per_sec(), Ok(bytes), "{input:?}");
            let formatted = if state.enabled {
                format!("{} {}", state.amount, state.unit.label())
            } else {
                "0".to_string()
            };
            assert_eq!(formatted, canonical, "{input:?}");
        }
    }

    #[test]
    fn speed_limit_draft_round_trips_through_toggle_and_units() {
        let mut state = BandwidthLimit::default();
        assert_eq!(state.bytes_per_sec(), Ok(0));
        assert_eq!(state.unit, SpeedUnit::Megabytes);
        state.enabled = true;
        assert_eq!(state.bytes_per_sec(), Ok(5 * 1024 * 1024));
        state.amount = "512".to_string();
        state.unit = SpeedUnit::Kilobytes;
        assert_eq!(state.bytes_per_sec(), Ok(512 * 1024));
        state.enabled = false;
        assert_eq!(state.bytes_per_sec(), Ok(0));
        state.enabled = true;
        assert_eq!(state.bytes_per_sec(), Ok(512 * 1024));
    }
}
