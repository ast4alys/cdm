//! Persisted desktop appearance preference.

use std::fmt;

/// Persisted theme preference.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum ThemeId {
    #[default]
    System,
    Light,
    Dark,
}

impl ThemeId {
    /// Parse a persisted theme name; unknown values fall back to `System`.
    pub fn from_text(text: &str) -> Self {
        match text {
            "dark" => ThemeId::Dark,
            "light" => ThemeId::Light,
            _ => ThemeId::System,
        }
    }

    /// Port of `theme_to_text()`.
    pub fn as_text(self) -> &'static str {
        match self {
            ThemeId::Dark => "dark",
            ThemeId::Light => "light",
            ThemeId::System => "system",
        }
    }

    /// Resolve `System` against a desktop preference. The platform layer owns
    /// detecting that preference; callers pass the result in.
    pub fn resolved(self, system_is_dark: bool) -> Self {
        match self {
            ThemeId::System if system_is_dark => ThemeId::Dark,
            ThemeId::System => ThemeId::Light,
            other => other,
        }
    }
}

impl fmt::Display for ThemeId {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(self.as_text())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn theme_text_round_trips_and_unknown_falls_back_to_system() {
        for theme in [ThemeId::System, ThemeId::Light, ThemeId::Dark] {
            assert_eq!(ThemeId::from_text(theme.as_text()), theme);
        }
        assert_eq!(ThemeId::from_text("sepia"), ThemeId::System);
        assert_eq!(ThemeId::from_text(""), ThemeId::System);
    }
}
