//! Map the desktop design palette onto GPUI Kit semantic roles.

use crate::theme::ThemeId;
use gpui_kit::component::{Theme, ThemeColor, ThemeMode};
use gpui_kit::{App, Hsla, WindowAppearance, px, rgba};

use super::tokens::{BODY_SIZE, CONTROL_RADIUS, FONT_FAMILY, MONO_FONT_FAMILY, OVERLAY_RADIUS};

/// Whether an OS window appearance should use the dark palette.
pub(crate) fn appearance_is_dark(appearance: WindowAppearance) -> bool {
    matches!(
        appearance,
        WindowAppearance::Dark | WindowAppearance::VibrantDark
    )
}

/// Resolve the persisted `system|light|dark` setting to a GPUI Kit mode.
pub(crate) fn mode_for(theme: ThemeId, system_is_dark: bool) -> ThemeMode {
    match theme.resolved(system_is_dark) {
        ThemeId::Dark => ThemeMode::Dark,
        ThemeId::Light | ThemeId::System => ThemeMode::Light,
    }
}

/// Install the product palette for `theme` into the global GPUI Kit theme.
///
/// The mode is loaded first because [`Theme::change`] replaces the colors with
/// the registered theme for that mode. The palette edit runs afterwards so the
/// product colors are the final value.
pub(crate) fn apply(theme: ThemeId, system_is_dark: bool, cx: &mut App) -> ThemeMode {
    let mode = mode_for(theme, system_is_dark);
    if Theme::global(cx).mode != mode {
        Theme::change(mode, None, cx);
    }

    let colors = theme_colors(mode.is_dark());
    Theme::update(cx, |theme| {
        theme.colors = colors;
        theme.font_family = FONT_FAMILY.into();
        theme.mono_font_family = MONO_FONT_FAMILY.into();
        theme.font_size = px(BODY_SIZE);
        theme.radius = px(CONTROL_RADIUS);
        theme.radius_lg = px(OVERLAY_RADIUS);
        theme.motion.duration_fast = super::tokens::HOVER_DURATION;
        theme.motion.duration_normal = super::tokens::DISCLOSURE_DURATION;
        theme.shadow = false;
    });
    mode
}

/// Convert the pure palette to GPUI Kit's semantic color roles.
///
/// `dark` selects the component defaults used as a base for roles this product
/// palette does not name. Every role that participates in the app is assigned
/// explicitly below.
fn theme_colors(dark: bool) -> ThemeColor {
    let mut colors = if dark {
        *ThemeColor::dark()
    } else {
        *ThemeColor::light()
    };

    let palette_roles = if dark { DARK_ROLES } else { LIGHT_ROLES };
    let background = palette_roles.bg();
    let surface = palette_roles.surface();
    let surface_2 = palette_roles.surface_hover();
    let border = palette_roles.border();
    let foreground = palette_roles.text_primary();
    let muted_foreground = palette_roles.text_muted();
    let primary = palette_roles.accent();
    let primary_hover = primary.opacity(0.90);
    let primary_foreground = palette_roles.on_accent();
    let selection = palette_roles.selection();
    let sidebar_accent = selection;
    let white = primary_foreground;
    let success = palette_roles.success();
    let success_hover = success;
    let success_foreground = background;
    let danger = palette_roles.danger();
    let danger_hover = danger;
    let danger_foreground = background;
    let warning = palette_roles.warning();
    let warning_hover = warning;
    let warning_foreground = background;
    let info = primary;
    let info_foreground = primary_foreground;
    let overlay = palette_roles.scrim();
    let transparent = gpui_kit::transparent_black();

    colors.background = background;
    colors.foreground = foreground;
    colors.popover = surface;
    colors.popover_foreground = foreground;
    colors.primary = primary;
    colors.primary_foreground = primary_foreground;
    colors.primary_hover = primary_hover;
    colors.primary_active = primary_hover;
    colors.secondary = surface_2;
    colors.secondary_foreground = foreground;
    colors.secondary_hover = border;
    colors.secondary_active = border;
    colors.muted = surface_2;
    colors.muted_foreground = muted_foreground;
    colors.accent = selection;
    colors.accent_foreground = foreground;
    colors.danger = danger;
    colors.danger_hover = danger_hover;
    colors.danger_active = danger_hover;
    colors.danger_foreground = danger_foreground;
    colors.success = success;
    colors.success_hover = success_hover;
    colors.success_active = success_hover;
    colors.success_foreground = success_foreground;
    colors.warning = warning;
    colors.warning_hover = warning_hover;
    colors.warning_active = warning;
    colors.warning_foreground = warning_foreground;
    colors.info = info;
    colors.info_hover = info;
    colors.info_active = info;
    colors.info_foreground = info_foreground;
    colors.border = border;
    colors.input = palette_roles.control_edge();
    colors.ring = primary;
    colors.selection = selection;
    colors.caret = primary;
    colors.link = primary;
    colors.link_hover = primary_hover;
    colors.link_active = primary;
    colors.overlay = overlay;
    colors.window_border = border;
    colors.drag_border = primary;
    colors.drop_target = selection;

    colors.group_box = surface;
    colors.group_box_foreground = foreground;
    colors.accordion = surface;
    colors.description_list_label = surface_2;
    colors.description_list_label_foreground = foreground;

    colors.sidebar = background;
    colors.sidebar_foreground = foreground;
    colors.sidebar_border = border;
    colors.sidebar_accent = sidebar_accent;
    colors.sidebar_accent_foreground = foreground;
    colors.sidebar_primary = primary;
    colors.sidebar_primary_foreground = primary_foreground;

    colors.status_bar = background;
    colors.status_bar_border = border;
    colors.title_bar = background;
    colors.title_bar_border = border;

    colors.tab = transparent;
    colors.tab_active = surface_2;
    colors.tab_active_foreground = foreground;
    colors.tab_bar = surface;
    colors.tab_bar_segmented = surface_2;
    colors.tab_foreground = muted_foreground;

    colors.list = surface;
    colors.list_hover = surface_2;
    colors.list_active = selection;
    colors.list_active_border = primary;
    colors.list_even = surface;
    colors.list_head = background;
    colors.list_highlight_foreground = primary;

    colors.table = surface;
    colors.table_hover = surface_2;
    colors.table_active = selection;
    colors.table_active_border = primary;
    colors.table_even = surface;
    colors.table_head = surface;
    colors.table_head_foreground = muted_foreground;
    colors.table_foot = surface;
    colors.table_foot_foreground = muted_foreground;
    colors.table_row_border = border;

    colors.button = background;
    colors.button_foreground = foreground;
    colors.button_hover = surface_2;
    colors.button_active = border;
    colors.button_primary = primary;
    colors.button_primary_foreground = primary_foreground;
    colors.button_primary_hover = primary_hover;
    colors.button_primary_active = primary_hover;
    colors.button_secondary = surface_2;
    colors.button_secondary_foreground = foreground;
    colors.button_secondary_hover = surface_2;
    colors.button_secondary_active = border;
    colors.button_danger = danger;
    colors.button_danger_foreground = danger_foreground;
    colors.button_danger_hover = danger_hover;
    colors.button_danger_active = danger_hover;
    colors.button_success = success;
    colors.button_success_foreground = success_foreground;
    colors.button_success_hover = success_hover;
    colors.button_success_active = success_hover;
    colors.button_warning = warning;
    colors.button_warning_foreground = warning_foreground;
    colors.button_warning_hover = warning_hover;
    colors.button_warning_active = warning;
    colors.button_info = info;
    colors.button_info_foreground = info_foreground;
    colors.button_info_hover = info;
    colors.button_info_active = info;

    colors.progress_bar = primary;
    colors.scrollbar = background;
    colors.scrollbar_thumb = border;
    colors.scrollbar_thumb_hover = muted_foreground;
    colors.skeleton = surface_2;
    colors.slider_bar = surface_2;
    colors.slider_thumb = primary;
    colors.switch = palette_roles.control_edge();
    colors.switch_thumb = white;

    colors.chart_1 = primary;
    colors.chart_2 = info;
    colors.chart_3 = muted_foreground;
    colors.chart_4 = warning;
    colors.chart_5 = warning;
    colors.chart_bullish = success;
    colors.chart_bearish = danger;
    colors.chart_grid = border;

    colors.red = danger;
    colors.red_light = surface_2;
    colors.green = success;
    colors.green_light = surface_2;
    colors.blue = info;
    colors.blue_light = selection;
    colors.yellow = warning_hover;
    colors.yellow_light = surface_2;
    colors.magenta = muted_foreground;
    colors.magenta_light = surface_2;
    colors.cyan = primary;
    colors.cyan_light = selection;

    colors
}

struct Palette {
    bg: u32,
    surface: u32,
    surface_hover: u32,
    border: u32,
    text_primary: u32,
    text_muted: u32,
    accent: u32,
    on_accent: u32,
    success: u32,
    warning: u32,
    danger: u32,
    selection: u32,
    control_edge: u32,
    scrim: u32,
}

macro_rules! color_roles {
    ($($name:ident),+ $(,)?) => {
        impl Palette {
            $(fn $name(&self) -> Hsla { rgba(self.$name).into() })+
        }
    };
}

color_roles!(
    bg,
    surface,
    surface_hover,
    border,
    text_primary,
    text_muted,
    accent,
    on_accent,
    success,
    warning,
    danger,
    selection,
    control_edge,
    scrim
);

const LIGHT_ROLES: Palette = Palette {
    bg: 0xF4F6F8FF,
    surface: 0xFFFFFFFF,
    surface_hover: 0xEAF0F4FF,
    border: 0xCBD4DCFF,
    text_primary: 0x16232DFF,
    text_muted: 0x475866FF,
    accent: 0x005B73FF,
    on_accent: 0xFFFFFFFF,
    success: 0x17613EFF,
    warning: 0x795000FF,
    danger: 0xA02C39FF,
    selection: 0xDCEFF4FF,
    control_edge: 0x697C88FF,
    scrim: 0x10182052,
};

const DARK_ROLES: Palette = Palette {
    bg: 0x14181DFF,
    surface: 0x1B2128FF,
    surface_hover: 0x28323DFF,
    border: 0x394550FF,
    text_primary: 0xEEF3F7FF,
    text_muted: 0xB1BEC9FF,
    accent: 0x72D4E9FF,
    on_accent: 0x102329FF,
    success: 0x80D8A8FF,
    warning: 0xF1C574FF,
    danger: 0xFFA4ADFF,
    selection: 0x203942FF,
    control_edge: 0x8293A1FF,
    scrim: 0x00000066,
};

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn system_theme_tracks_window_appearance() {
        assert_eq!(mode_for(ThemeId::System, true), ThemeMode::Dark);
        assert_eq!(mode_for(ThemeId::System, false), ThemeMode::Light);
        assert!(appearance_is_dark(WindowAppearance::VibrantDark));
        assert!(!appearance_is_dark(WindowAppearance::VibrantLight));
    }

    #[test]
    fn text_and_control_contrast_meet_the_spec() {
        fn luminance(color: u32) -> f64 {
            let [r, g, b, _] = color.to_be_bytes();
            let linear = |v: u8| {
                let v = f64::from(v) / 255.;
                if v <= 0.04045 {
                    v / 12.92
                } else {
                    ((v + 0.055) / 1.055).powf(2.4)
                }
            };
            linear(r) * 0.2126 + linear(g) * 0.7152 + linear(b) * 0.0722
        }
        let check = |a, b, minimum| {
            let (a, b) = (luminance(a), luminance(b));
            assert!((a.max(b) + 0.05) / (a.min(b) + 0.05) >= minimum);
        };
        for p in [LIGHT_ROLES, DARK_ROLES] {
            for bg in [p.bg, p.surface, p.selection, p.surface_hover] {
                for fg in [
                    p.text_primary,
                    p.text_muted,
                    p.accent,
                    p.success,
                    p.warning,
                    p.danger,
                ] {
                    check(fg, bg, 4.5);
                }
                check(p.accent, bg, 3.);
                check(p.control_edge, bg, 3.);
            }
            check(p.on_accent, p.accent, 4.5);
        }
    }
}
