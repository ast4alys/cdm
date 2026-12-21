//! GPUI front end for cdm.
//!
//! The window is a sidebar workspace: a fixed four-destination sidebar and a
//! main pane with the search/action toolbar, section header, download list, and
//! a persistent full-width status bar. All state lives in
//! [`crate::model::AppModel`]; these modules only render it and forward clicks
//! back into the model.

mod actions;
mod bandwidth;
mod commands;
mod dialogs;
mod forms;
mod menu;
mod offer;
mod root;
mod settings;
mod sidebar;
mod statusbar;
mod table;
mod theme_bridge;
mod tokens;
mod toolbar;
mod update;

pub use root::RootView;

#[cfg(test)]
use gpui_kit::WindowBounds;
use gpui_kit::{App, AppContext, WindowOptions, px, size};
use std::borrow::Cow;

/// Fixed width of the navigation sidebar in physical pixels. This is a pane
/// measurement (the label column plus the component inset), not spacing or
/// type; the status bar and main content share the remaining width.
pub(crate) const SIDEBAR_WIDTH: f32 = 220.0;

/// Smallest supported window size. The fixed sidebar and the main pane's
/// search/action row still fit without clipping below this width, so the window
/// manager clamps the resize instead of hiding controls.
pub(crate) const MIN_WINDOW_WIDTH: f32 = 900.0;
pub(crate) const MIN_WINDOW_HEIGHT: f32 = 600.0;

/// Default UI family, resolved from the bundled `assets/fonts/Inter-*.ttf`
/// faces. The three bundled weights keep medium and semibold text from
/// collapsing onto the regular or bold face.
pub(crate) const FONT_FAMILY: &str = "Inter";

/// Family for aligned numeric data, resolved from the bundled
/// `assets/fonts/JetBrainsMono-*.ttf` faces.
pub(crate) const MONO_FONT_FAMILY: &str = "JetBrains Mono";

/// Open one focused browser-offer utility window. The native host has already
/// ensured the daemon exists, so this path never starts the manager or daemon.
pub fn run_offer(offer_id: u32) -> Result<(), String> {
    offer::run(offer_id)
}

/// Starts the GPUI Kit application and opens the main window.
pub fn run() {
    gpui_kit::application()
        // The app uses the full Lucide catalog for navigation, toolbar, and row
        // icons, so register AllAssets rather than the default component subset.
        .with_assets(gpui_kit::assets::AllAssets)
        .run(|cx: &mut App| {
            gpui_kit::init(cx);
            // GPUI recommends ClearType-style subpixel antialiasing on Linux,
            // which leaves colored fringes on glyph edges at interface sizes.
            // Grayscale antialiasing is smoother and matches the calm,
            // low-contrast surfaces the product uses.
            cx.set_text_rendering_mode(gpui_kit::TextRenderingMode::Grayscale);
            actions::init(cx);
            // Menus are built from the live keymap, so install them after the
            // bindings and before the first window exists.
            actions::install_menus(cx);
            load_fonts(cx);

            let (bounds, minimum_size) = crate::platform::main_window_geometry(
                cx,
                size(px(1180.), px(760.)),
                size(px(MIN_WINDOW_WIDTH), px(MIN_WINDOW_HEIGHT)),
            );
            gpui_kit::open_window(
                WindowOptions {
                    window_bounds: Some(bounds),
                    // Native decorations keep drag/resize behavior platform
                    // correct; only the title and the layout minimum are ours.
                    titlebar: Some(gpui_kit::TitlebarOptions {
                        title: Some("CDM".into()),
                        ..Default::default()
                    }),
                    window_min_size: Some(minimum_size),
                    ..Default::default()
                },
                cx,
                |window, cx| cx.new(|cx| RootView::new(window, cx)),
            )
            .expect("failed to open the CDM window");
            cx.activate(true);
        });
}

fn load_fonts(cx: &App) {
    // Bundled faces, not host lookups: the executable is self-contained and a
    // missing system font cannot silently change metrics between machines.
    let fonts = vec![
        Cow::Borrowed(include_bytes!("../../../assets/fonts/Inter-Regular.ttf").as_slice()),
        Cow::Borrowed(include_bytes!("../../../assets/fonts/Inter-Medium.ttf").as_slice()),
        Cow::Borrowed(include_bytes!("../../../assets/fonts/Inter-SemiBold.ttf").as_slice()),
        Cow::Borrowed(include_bytes!("../../../assets/fonts/JetBrainsMono-Regular.ttf").as_slice()),
        Cow::Borrowed(include_bytes!("../../../assets/fonts/JetBrainsMono-Medium.ttf").as_slice()),
    ];
    if let Err(error) = cx.text_system().add_fonts(fonts) {
        tracing::warn!("failed to load bundled UI fonts: {error:#}");
    }
}

/// Create a root view in an initialized test window. Component widgets read
/// the global GPUI Kit theme, so every UI test must run `gpui_kit::init` first.
#[cfg(test)]
pub(crate) fn add_root_window(
    cx: &mut gpui_kit::TestAppContext,
) -> (gpui_kit::Entity<RootView>, &mut gpui_kit::VisualTestContext) {
    cx.update(|cx| {
        gpui_kit::init(cx);
        actions::init(cx);
    });
    let (handle, view) = cx.update(|cx| {
        let bounds = gpui_kit::Bounds::maximized(None, cx);
        gpui_kit::open_window(
            WindowOptions {
                window_bounds: Some(WindowBounds::Windowed(bounds)),
                ..Default::default()
            },
            cx,
            |window, cx| cx.new(|cx| RootView::new(window, cx)),
        )
        .expect("open test window")
    });
    (
        view,
        gpui_kit::VisualTestContext::from_window(handle, cx).into_mut(),
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::test::TestWindowExt as _;

    #[gpui_kit::test]
    fn shell_keeps_the_sidebar_fixed_and_reserves_the_status_bar(
        cx: &mut gpui_kit::TestAppContext,
    ) {
        let (view, cx) = add_root_window(cx);
        let handle = cx.windows()[0];

        cx.simulate_window_resize(handle, size(px(1180.), px(760.)));
        cx.update(|window, cx| window.render_frame(cx));
        let wide_sidebar = cx.debug_bounds("sidebar").expect("sidebar is rendered");
        let wide_list = cx
            .debug_bounds("download-list")
            .expect("download list is rendered");

        cx.simulate_window_resize(handle, size(px(MIN_WINDOW_WIDTH), px(MIN_WINDOW_HEIGHT)));
        cx.update(|window, cx| window.render_frame(cx));
        let viewport = cx.update(|window, _| window.viewport_size());
        let sidebar = cx.debug_bounds("sidebar").expect("sidebar is rendered");
        let list = cx
            .debug_bounds("download-list")
            .expect("download list is rendered");
        let status = cx
            .debug_bounds("status-bar")
            .expect("status bar is rendered");

        assert_eq!(wide_sidebar.size.width, px(SIDEBAR_WIDTH));
        assert_eq!(sidebar.size.width, px(SIDEBAR_WIDTH));
        assert!(list.size.width < wide_list.size.width);
        assert_eq!(list.size.width, viewport.width - sidebar.size.width);
        assert!(list.size.height > px(0.));

        // The main pane owns the surplus height; the status bar stays on the
        // bottom edge instead of being pushed out of the window.
        assert!(sidebar.origin.y <= list.origin.y);
        assert!(status.origin.y >= list.origin.y + list.size.height - px(1.));
        let status_bottom = status.origin.y + status.size.height;
        assert!(status_bottom <= viewport.height + px(1.));
        assert!(status_bottom >= viewport.height - px(1.));
        assert_eq!(status.size.width, viewport.width);

        // The documented minimum must keep the toolbar's search and action
        // controls reachable rather than clipping their trailing edge.
        let search = cx.update(|window, _| window.find("search").bounds());
        let add = cx.update(|window, _| window.find("action-add").bounds());
        assert!(search.origin.x + search.size.width <= viewport.width);
        assert!(add.origin.x + add.size.width <= viewport.width);
        assert!(cx.debug_bounds("topbar").is_some());
        assert!(cx.debug_bounds("section-header").is_some());
        assert!(cx.debug_bounds("sidebar-brand").is_some());

        assert!(view.read_with(cx, |view, _| view.model.connected));
    }
}
