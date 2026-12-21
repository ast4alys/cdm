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
}

impl SpeedLimitError {
    pub(crate) fn message(self) -> &'static str {
        match self {
            Self::InvalidAmount => "Enter a positive number, such as 1.5.",
            Self::TooLow => "Enter a speed of at least 1 B/s.",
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
        let scaled = bytes * 100;
        let unit = SpeedUnit::ALL
            .into_iter()
            .rev()
            .find(|unit| bytes >= unit.multiplier() && scaled.is_multiple_of(unit.multiplier()))
            .unwrap_or(SpeedUnit::Bytes);
        let amount = scaled / unit.multiplier();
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
        if !self.enabled {
            return Ok(0);
        }
        let amount = self.amount.trim_matches(speed_space);
        if !amount
            .bytes()
            .all(|byte| byte.is_ascii_digit() || byte == b'.')
        {
            return Err(SpeedLimitError::InvalidAmount);
        }
        match parse_speed_limit(&format!("{amount} {}", self.unit.label()))? {
            0 => Err(SpeedLimitError::TooLow),
            bytes => Ok(bytes),
        }
    }
}

fn speed_space(ch: char) -> bool {
    matches!(ch, ' ' | '\t'..='\r')
}

// Keep the TOML and Rust input implementations in sync through the shared
// tests/fixtures/speed_limits.txt cases.
fn parse_speed_limit(input: &str) -> Result<u64, SpeedLimitError> {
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

    let mut bytes = 0;
    for digit in whole.bytes() {
        bytes = bytes * 10 + u64::from(digit - b'0');
        if bytes > MAX_SPEED_LIMIT {
            return Err(SpeedLimitError::TooHigh);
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
    let bytes = bytes * multiplier + carry;
    if bytes > MAX_SPEED_LIMIT || (remainder && bytes == MAX_SPEED_LIMIT) {
        return Err(SpeedLimitError::TooHigh);
    }
    if bytes == 0 && remainder {
        return Err(SpeedLimitError::TooLow);
    }
    Ok(bytes)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn speed_strings_match_the_toml_contract() {
        for line in include_str!("../../../tests/fixtures/speed_limits.txt").lines() {
            let (input, expected) = line.split_once('|').unwrap();
            let (bytes, canonical) = expected.split_once('|').unwrap();
            if bytes == "-" {
                assert!(parse_speed_limit(input).is_err(), "{input:?}");
                continue;
            }

            let bytes = bytes.parse::<u64>().unwrap();
            assert_eq!(parse_speed_limit(input), Ok(bytes), "{input:?}");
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
