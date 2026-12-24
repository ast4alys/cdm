//! Dismissible update banner.
//!
//! The banner is a passive notification built from the `Alert` primitive. All
//! update state and network policy live in the daemon; clicking "Check again"
//! sends `MSG_UPDATE_CHECK_V1`, and Settings → Updates remains the permanent
//! place to review the full status.

use super::components::ButtonLabel as _;
use gpui_kit::component::{
    ActiveTheme as _,
    alert::Alert,
    button::{Button, ButtonVariants as _},
    h_flex,
};
use gpui_kit::{Context, Div, IntoElement, Stateful, div, prelude::*, px};

use crate::model::AppModel;

use super::{RootView, components, tokens::*};

/// Render the banner when a newer release is available and not dismissed.
pub(super) fn update_banner(
    model: &AppModel,
    dismissed: Option<&str>,
    cx: &mut Context<RootView>,
) -> Option<Stateful<Div>> {
    let status = model.update.as_ref()?;
    if !status.banner_visible() || dismissed == Some(status.latest_version.as_str()) {
        return None;
    }
    let border = cx.theme().border;
    let notes = status.notes_url.clone();

    Some(
        div()
            .id("update-banner")
            .flex()
            .items_start()
            .flex_wrap()
            .gap(px(GAP))
            .px(px(REGION))
            .py(px(GAP))
            .flex_shrink_0()
            .border_b_1()
            .border_color(border)
            .debug_selector(|| "update-banner".to_string())
            .child(div().flex_1().min_w_0().child(
                Alert::info("update-banner-alert", status.guidance()).title(status.banner_text()),
            ))
            .child(
                h_flex()
                    .flex_wrap()
                    .max_w_full()
                    .gap(px(GAP))
                    .child(banner_action(
                        "update-banner-notes",
                        components::button("update-banner-notes")
                            .outline()
                            .caption("Release notes")
                            .on_click(move |_, _, _| crate::platform::open_url(&notes)),
                    ))
                    .child(banner_action(
                        "update-banner-check",
                        components::button("update-banner-check")
                            .outline()
                            .caption("Check again")
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.check_for_updates(true, window, cx);
                            })),
                    ))
                    .child(banner_action(
                        "update-banner-dismiss",
                        components::button("update-banner-dismiss")
                            .ghost()
                            .caption("Dismiss")
                            .on_click(cx.listener(|this, _, _, cx| this.dismiss_update_banner(cx))),
                    )),
            ),
    )
}

/// Wrap a banner button so its existing `update-banner-*` debug selector
/// points at the same hit target the tests click.
fn banner_action(id: &'static str, button: Button) -> impl IntoElement {
    div().debug_selector(move || id.to_string()).child(button)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::UpdateStatus;
    use gpui_kit::component::WindowExt as _;
    use gpui_kit::test::TestWindowExt as _;
    use gpui_kit::{Modifiers, TestAppContext};

    fn draw(cx: &mut gpui_kit::VisualTestContext) {
        cx.update(|window, cx| window.draw(cx).clear(cx));
    }

    fn show_available(view: &mut RootView) {
        view.model.update = Some(UpdateStatus {
            ok: true,
            checked: true,
            available: true,
            current_version: "0.3.1-rc1".to_string(),
            latest_version: "0.4.0".to_string(),
            notes_url: "https://example.test/releases/v0.4.0".to_string(),
            asset_url: "https://example.test/cdm.AppImage".to_string(),
            ..UpdateStatus::default()
        });
    }

    #[gpui_kit::test]
    fn banner_shows_for_an_available_release_and_dismisses(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            show_available(view);
            cx.notify();
        });
        draw(cx);
        assert!(
            cx.debug_bounds("update-banner").is_some(),
            "the banner should render for an available release"
        );

        let dismiss = cx
            .debug_bounds("update-banner-dismiss")
            .expect("dismiss button is rendered");
        cx.simulate_click(dismiss.center(), Modifiers::none());
        draw(cx);
        assert!(
            cx.debug_bounds("update-banner").is_none(),
            "dismissing should hide the banner"
        );
        assert_eq!(
            view.read_with(cx, |view, _| view.update_banner_dismissed.clone()),
            Some("0.4.0".to_string())
        );
    }

    #[gpui_kit::test]
    fn banner_hides_when_the_build_is_up_to_date(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, _| {
            view.model.update = Some(UpdateStatus {
                ok: true,
                checked: true,
                available: false,
                current_version: "0.4.0".to_string(),
                latest_version: "0.4.0".to_string(),
                ..UpdateStatus::default()
            });
        });
        draw(cx);
        assert!(cx.debug_bounds("update-banner").is_none());
    }

    #[gpui_kit::test]
    fn banner_actions_stay_reachable_at_the_minimum_width(cx: &mut TestAppContext) {
        use crate::ui::{MIN_WINDOW_HEIGHT, MIN_WINDOW_WIDTH};
        use gpui_kit::{px, size};

        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            show_available(view);
            cx.notify();
        });
        let handle = cx.windows()[0];
        cx.simulate_window_resize(handle, size(px(MIN_WINDOW_WIDTH), px(MIN_WINDOW_HEIGHT)));
        cx.update(|window, cx| window.render_frame(cx));

        let viewport = cx.update(|window, _| window.viewport_size());
        let banner = cx
            .debug_bounds("update-banner")
            .expect("the banner is rendered");
        assert!(banner.size.width <= viewport.width + px(1.));
        for selector in [
            "update-banner-notes",
            "update-banner-check",
            "update-banner-dismiss",
        ] {
            let action = cx
                .debug_bounds(selector)
                .unwrap_or_else(|| panic!("{selector} is rendered"));
            assert!(
                action.origin.x + action.size.width <= viewport.width + px(1.),
                "{selector} must stay reachable at the minimum window width"
            );
        }
    }

    #[gpui_kit::test]
    fn check_again_reports_a_disconnected_daemon(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            show_available(view);
            cx.notify();
        });
        draw(cx);

        let check = cx
            .debug_bounds("update-banner-check")
            .expect("check button is rendered");
        cx.simulate_click(check.center(), Modifiers::none());
        draw(cx);

        let notices = cx.update(|window, cx| window.notifications(cx).len());
        assert_eq!(notices, 1, "the check result should be a notification");
    }
}
