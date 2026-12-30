//! GPUI Kit entry points for the desktop workspace and browser offer window.

mod actions;
mod bandwidth;
mod batch;
mod commands;
mod components;
mod dialogs;
mod forms;
mod menu;
mod offer;
mod queues;
mod refresh;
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

pub(crate) const MIN_WINDOW_WIDTH: f32 = tokens::MIN_CLIENT;
pub(crate) const MIN_WINDOW_HEIGHT: f32 = tokens::MIN_CLIENT;

/// Open one focused browser-offer utility window. The native host has already
/// ensured the daemon exists, so this path never starts the manager or daemon.
pub fn run_offer(offer_id: u32) -> Result<(), String> {
    offer::run(offer_id)
}

/// Starts the GPUI Kit application and opens the main window.
pub fn run(browser_batch: Option<crate::model::batch::BrowserBatch>) {
    gpui_kit::application()
        // The app uses the full Lucide catalog for navigation, toolbar, and row
        // icons, so register AllAssets rather than the default component subset.
        .with_assets(gpui_kit::assets::AllAssets)
        .run(move |cx: &mut App| {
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
                size(px(tokens::MAIN_WIDTH), px(tokens::MAIN_HEIGHT)),
                size(px(MIN_WINDOW_WIDTH), px(MIN_WINDOW_HEIGHT)),
            );
            let tiling = crate::platform::is_tiling_session();
            let (handle, view) = gpui_kit::open_window(
                WindowOptions {
                    window_bounds: Some(bounds),
                    titlebar: Some(crate::platform::main_window_titlebar()),
                    window_decorations: Some(crate::platform::preferred_window_decorations(
                        cx, tiling,
                    )),
                    window_min_size: Some(minimum_size),
                    ..Default::default()
                },
                cx,
                |window, cx| cx.new(|cx| RootView::new(window, cx, tiling)),
            )
            .expect("failed to open the CDM window");
            if let Some(batch) = browser_batch {
                handle
                    .update(cx, |_, window, cx| {
                        view.update(cx, |view, cx| {
                            view.open_browser_batch(batch, window, cx);
                        });
                        window.on_next_frame(|window, _| {
                            window.refresh();
                            window.on_next_frame(|_, _| crate::platform::report_browser_ready());
                        });
                    })
                    .expect("failed to open the browser batch dialog");
            }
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
    add_root_window_for_session(cx, false)
}

#[cfg(test)]
fn add_root_window_for_session(
    cx: &mut gpui_kit::TestAppContext,
    tiling: bool,
) -> (gpui_kit::Entity<RootView>, &mut gpui_kit::VisualTestContext) {
    cx.update(|cx| {
        gpui_kit::init(cx);
        actions::init(cx);
        load_fonts(cx);
    });
    let (handle, view) = cx.update(|cx| {
        let bounds = gpui_kit::Bounds::centered(
            None,
            size(px(tokens::MAIN_WIDTH), px(tokens::MAIN_HEIGHT)),
            cx,
        );
        gpui_kit::open_window(
            WindowOptions {
                window_bounds: Some(WindowBounds::Windowed(bounds)),
                titlebar: Some(crate::platform::main_window_titlebar()),
                ..Default::default()
            },
            cx,
            |window, cx| cx.new(|cx| RootView::new(window, cx, tiling)),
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
    fn window_regression_title_bar_follows_negotiated_decorations(
        cx: &mut gpui_kit::TestAppContext,
    ) {
        use gpui_kit::{Decorations, Tiling};

        if !crate::platform::supports_negotiated_client_decorations() {
            return;
        }
        let (_, cx) = add_root_window(cx);
        let handle = cx.windows()[0];
        cx.simulate_window_decorations_change(handle, Decorations::Server);
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert!(window.try_find("title-bar").is_none());
        });
        cx.simulate_window_decorations_change(
            handle,
            Decorations::Client {
                tiling: Tiling::default(),
            },
        );
        cx.simulate_window_resize(handle, size(px(MIN_WINDOW_WIDTH), px(MIN_WINDOW_HEIGHT)));
        let title = cx.update(|window, cx| {
            window.render_frame(cx);
            for id in ["title-bar", "minimize", "maximize", "close"] {
                assert!(window.find(id).visible());
            }
            window.click("navigation", cx);
            window.find("title-bar").bounds()
        });
        assert!(cx.debug_bounds("sidebar").unwrap().top() >= title.bottom());
        cx.update(|window, cx| window.click("close", cx));
        assert!(cx.windows().is_empty());
    }

    #[gpui_kit::test]
    fn tiling_session_omits_title_bar_even_with_client_decorations(
        cx: &mut gpui_kit::TestAppContext,
    ) {
        if !crate::platform::supports_negotiated_client_decorations() {
            return;
        }
        let (_, cx) = add_root_window_for_session(cx, true);
        cx.simulate_window_decorations_change(
            cx.windows()[0],
            gpui_kit::Decorations::Client {
                tiling: gpui_kit::Tiling::default(),
            },
        );
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert!(window.try_find("title-bar").is_none());
        });
    }

    #[gpui_kit::test]
    fn shell_keeps_actions_reachable_with_a_drawer_at_minimum_width(
        cx: &mut gpui_kit::TestAppContext,
    ) {
        let (_, cx) = add_root_window(cx);
        let handle = cx.windows()[0];
        cx.simulate_window_resize(
            handle,
            size(px(tokens::MAIN_WIDTH), px(tokens::MAIN_HEIGHT)),
        );
        cx.update(|window, cx| window.render_frame(cx));
        assert_eq!(
            cx.debug_bounds("sidebar").unwrap().size.width,
            px(tokens::SIDEBAR)
        );

        cx.simulate_window_resize(handle, size(px(MIN_WINDOW_WIDTH), px(MIN_WINDOW_HEIGHT)));
        cx.update(|window, cx| window.render_frame(cx));
        assert!(cx.debug_bounds("sidebar").is_none());
        assert_eq!(
            cx.debug_bounds("topbar").unwrap().size.height,
            px(tokens::TOOLBAR)
        );
        assert_eq!(
            cx.debug_bounds("status-bar").unwrap().size.height,
            px(tokens::FOOTER)
        );
        assert!(cx.debug_bounds("action-add").unwrap().right() <= px(MIN_WINDOW_WIDTH));
        cx.update(|window, cx| window.click("navigation", cx));
        cx.update(|window, cx| window.render_frame(cx));
        assert_eq!(
            cx.debug_bounds("sidebar").unwrap().size.width,
            px(tokens::DRAWER)
        );
        cx.update(|window, cx| window.press("escape", cx));
        cx.update(|window, cx| window.render_frame(cx));
        assert!(cx.debug_bounds("sidebar").is_none());
    }
}
