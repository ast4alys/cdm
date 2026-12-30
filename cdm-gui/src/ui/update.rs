//! In-app update status and actions. The daemon owns the update operation.

use super::components::ButtonLabel as _;
use gpui_kit::component::{
    ActiveTheme as _, Sizable as _, WindowExt as _,
    button::{Button, ButtonVariants as _},
    h_flex,
    link::Link,
    notification::Notification,
    progress::Progress,
};
use gpui_kit::{ClipboardItem, Context, Div, IntoElement, Stateful, div, prelude::*, px};

use crate::model::AppModel;

use super::{RootView, components, tokens::*};

pub(super) fn update_banner(
    model: &AppModel,
    dismissed: Option<&str>,
    cx: &mut Context<RootView>,
) -> Option<Stateful<Div>> {
    let status = model.update.as_ref()?;
    let busy = status.installing();
    let failed = status.phase == "failed";
    if !busy
        && ((!failed && !status.banner_visible())
            || dismissed == Some(status.latest_version.as_str()))
    {
        return None;
    }
    let theme = cx.theme();
    let (border, muted, destructive) = (theme.border, theme.muted_foreground, theme.danger);
    let notes = status.notes_url.clone();
    let command = status.update_command.clone();

    let heading = if status.latest_version.is_empty() {
        "Update failed".to_string()
    } else if status.ready_to_install() {
        format!("cdm {} is ready to install", status.latest_version)
    } else {
        format!(
            "Update available · {} → {}",
            status.current_version, status.latest_version
        )
    };

    let mut actions = h_flex().flex_wrap().max_w_full().gap(px(GAP));
    if status.can_apply && !busy {
        actions = actions.child(banner_action(
            "update-banner-install",
            components::button("update-banner-install")
                .primary()
                .caption(if failed {
                    "Retry update"
                } else {
                    "Install update"
                })
                .on_click(cx.listener(|this, _, _, cx| this.install_update(cx))),
        ));
    } else if status.managed && !command.is_empty() && !busy {
        let command = command.clone();
        actions = actions.child(banner_action(
            "update-banner-copy",
            components::button("update-banner-copy")
                .primary()
                .caption("Copy upgrade command")
                .on_click(move |_, window, cx| {
                    cx.write_to_clipboard(ClipboardItem::new_string(command.clone()));
                    window.push_notification(Notification::info("Upgrade command copied"), cx);
                }),
        ));
    }
    if !busy {
        actions = actions.child(banner_action(
            "update-banner-dismiss",
            components::button("update-banner-dismiss")
                .ghost()
                .caption("Dismiss")
                .on_click(cx.listener(|this, _, _, cx| this.dismiss_update_banner(cx))),
        ));
    }

    Some(
        div()
            .id("update-banner")
            .flex()
            .flex_col()
            .gap(px(GAP))
            .px(px(REGION))
            .py(px(GAP))
            .flex_shrink_0()
            .border_b_1()
            .border_color(border)
            .debug_selector(|| "update-banner".to_string())
            .child(
                h_flex()
                    .flex_wrap()
                    .gap(px(GAP))
                    .child(Text::Section.style(div()).child(heading))
                    .when(crate::model::is_http_url(&notes), |row| {
                        row.child(
                            div()
                                .debug_selector(|| "update-banner-notes".to_string())
                                .child(
                                    Link::new("update-banner-notes")
                                        .on_click(move |_, _, _| crate::platform::open_url(&notes))
                                        .child("Release notes"),
                                ),
                        )
                    })
                    .child(actions),
            )
            .when(status.managed && !command.is_empty(), |banner| {
                banner
                    .child(
                        Text::Help
                            .style(div())
                            .text_color(muted)
                            .child("Run this command in a terminal."),
                    )
                    .child(Text::Metric.style(div()).child(command))
            })
            .when(failed, |banner| {
                banner.child(
                    Text::Body
                        .style(div())
                        .text_color(destructive)
                        .child(status.error.clone()),
                )
            })
            .when_some(status.phase_label(), |banner, label| {
                banner
                    .child(Text::Help.style(div()).child(label.clone()))
                    .child(
                        Progress::new("update-progress")
                            .accessibility_label(label)
                            .loading(status.phase != "downloading")
                            .value(f32::from(status.progress))
                            .with_size(px(TRACK)),
                    )
            }),
    )
}

fn banner_action(id: &'static str, button: Button) -> impl IntoElement {
    div().debug_selector(move || id.to_string()).child(button)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::UpdateStatus;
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
            can_apply: true,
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
            "update-banner-install",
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
    fn install_reports_a_disconnected_daemon_inline(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            show_available(view);
            cx.notify();
        });
        draw(cx);

        let check = cx
            .debug_bounds("update-banner-install")
            .expect("install button is rendered");
        cx.simulate_click(check.center(), Modifiers::none());
        draw(cx);

        view.read_with(cx, |view, _| {
            let status = view.model.update.as_ref().unwrap();
            assert_eq!(status.phase, "failed");
            assert_eq!(status.error, "Reconnect to the daemon and try again.");
        });
    }
    #[gpui_kit::test]
    fn managed_release_copies_the_exact_command(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        let command = "sudo apt update && sudo apt upgrade cdm";
        view.update(cx, |view, cx| {
            show_available(view);
            let status = view.model.update.as_mut().unwrap();
            status.can_apply = false;
            status.managed = true;
            status.update_command = command.into();
            cx.notify();
        });
        draw(cx);
        assert!(cx.debug_bounds("update-banner-install").is_none());
        let copy = cx.debug_bounds("update-banner-copy").expect("Copy command");
        cx.simulate_click(copy.center(), Modifiers::none());
        let copied = cx.update(|_, cx| cx.read_from_clipboard().and_then(|item| item.text()));
        assert_eq!(copied.as_deref(), Some(command));
    }
}
