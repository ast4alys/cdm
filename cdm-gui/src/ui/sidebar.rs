//! Status destinations and independent file-type navigation.

use crate::model::{AppModel, FileTypeFilter, Status, StatusFilter};
use gpui_kit::assets::IconName;
use gpui_kit::component::{ActiveTheme as _, Icon};
use gpui_kit::{Context, IntoElement, Role, TestSupportExt as _, Window, div, prelude::*, px};

use super::toolbar::title;
use super::{RootView, actions, components, tokens::*};

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum SidebarTarget {
    Status(StatusFilter),
    Settings,
}

pub(super) const STATUSES: [StatusFilter; 7] = [
    StatusFilter::All,
    StatusFilter::Downloading,
    StatusFilter::Queued,
    StatusFilter::Paused,
    StatusFilter::Completed,
    StatusFilter::Failed,
    StatusFilter::Canceled,
];

pub(super) fn sidebar(
    view: &RootView,
    drawer: bool,
    window: &Window,
    cx: &mut Context<RootView>,
) -> impl IntoElement {
    let focus = &view.sidebar_focus;
    let filter = &view.model.downloads.filter;
    let file_type = filter.file_type();
    let selected_status = filter.status();
    let types_open = view.types_open;
    let focused = focus.is_focused(window);
    let active_settings = view.settings_open;
    let cursor = view.sidebar_target;
    let counts = status_counts(&view.model);
    let model_tab = filter.tab();
    div()
        .id("sidebar")
        .debug_selector(|| "sidebar".into())
        .w(px(if drawer { DRAWER } else { SIDEBAR }))
        .h_full()
        .flex_shrink_0()
        .flex()
        .flex_col()
        .bg(cx.theme().sidebar)
        .border_r(px(STROKE))
        .border_color(cx.theme().sidebar_border)
        .track_focus(focus)
        .tab_stop(true)
        .key_context(actions::SIDEBAR_CONTEXT)
        .child(
            div()
                .id("navigation-scroll")
                .flex_1()
                .min_h_0()
                .overflow_y_scroll()
                .px(px(GAP))
                .pt(px(INSET))
                .children(STATUSES.into_iter().zip(counts).map(|(status, count)| {
                    let target = SidebarTarget::Status(status);
                    let icon = match status {
                        StatusFilter::All => IconName::Folder,
                        StatusFilter::Downloading => components::status_icon(&Status::Active),
                        StatusFilter::Queued => components::status_icon(&Status::Queued),
                        StatusFilter::Paused => components::status_icon(&Status::Paused),
                        StatusFilter::Completed => components::status_icon(&Status::Done),
                        StatusFilter::Failed => components::status_icon(&Status::Error),
                        StatusFilter::Canceled => components::status_icon(&Status::Canceled),
                    };
                    let active = !active_settings
                        && (selected_status == status && model_tab == crate::model::Tab::All
                            || model_tab == crate::model::Tab::Downloading
                                && status == StatusFilter::Downloading
                            || model_tab == crate::model::Tab::Completed
                                && status == StatusFilter::Completed);
                    nav_row(
                        title(status),
                        icon,
                        count,
                        active,
                        focused && cursor == target,
                        cx,
                    )
                    .on_click(cx.listener(move |this, _, window, cx| {
                        this.activate_sidebar_target(target, window, cx);
                    }))
                    .test_support()
                }))
                .child(
                    div()
                        .flex()
                        .mt(px(REGION))
                        .pl(px(GAP + FOCUS_STROKE))
                        .child(
                            components::disclosure(
                                "file-type-disclosure",
                                file_type.label(),
                                types_open,
                            )
                            .accessibility_label(format!("File type: {}", file_type.label()))
                            .on_click(cx.listener(|this, _, _, cx| {
                                this.types_open = !this.types_open;
                                cx.notify();
                            })),
                        ),
                )
                .when(types_open, |panel| {
                    panel.children(FileTypeFilter::ALL.into_iter().map(|kind| {
                        nav_row(
                            kind.label(),
                            IconName::ListFilter,
                            0,
                            file_type == kind,
                            false,
                            cx,
                        )
                        .tab_stop(true)
                        .on_click(
                            cx.listener(move |this, _, _, cx| this.set_file_type_filter(kind, cx)),
                        )
                        .test_support()
                    }))
                }),
        )
        .child(
            div().p(px(INSET)).child(
                nav_row(
                    "Settings",
                    IconName::Settings,
                    0,
                    active_settings,
                    focused && cursor == SidebarTarget::Settings,
                    cx,
                )
                .on_click(cx.listener(|this, _, window, cx| {
                    this.activate_sidebar_target(SidebarTarget::Settings, window, cx);
                }))
                .test_support(),
            ),
        )
}

fn status_counts(model: &AppModel) -> [usize; 7] {
    let mut counts = [0; 7];
    for row in model.downloads.rows() {
        counts[0] += 1;
        let index = match row.status {
            Status::Active => 1,
            Status::Queued => 2,
            Status::Paused => 3,
            Status::Done => 4,
            Status::Error | Status::Expired => 5,
            Status::Canceled => 6,
            Status::Unknown(_) => continue,
        };
        counts[index] += 1;
    }
    counts
}

fn nav_row(
    label: &'static str,
    icon: IconName,
    count: usize,
    active: bool,
    focused: bool,
    cx: &Context<RootView>,
) -> gpui_kit::Stateful<gpui_kit::Div> {
    let theme = cx.theme();
    let hover = theme.table_hover;
    components::focus_ring(Text::Body.style(div()), cx, focused)
        .id(label)
        .relative()
        .flex()
        .items_center()
        .h(px(CONTROL))
        .gap(px(GAP))
        .px(px(GAP))
        .rounded(px(BADGE_RADIUS))
        .role(Role::Button)
        .aria_label(label)
        .aria_selected(active)
        .debug_selector(move || label.to_owned())
        .hover(move |row| row.bg(hover))
        .when(active, |row| {
            row.bg(theme.selection).child(
                div()
                    .absolute()
                    .left_0()
                    .top_0()
                    .bottom_0()
                    .w(px(FOCUS_STROKE))
                    .bg(theme.primary),
            )
        })
        .child(Icon::new(icon).size(px(ICON)).flex_shrink_0())
        .child(div().min_w_0().truncate().child(label))
        .when(count > 0, |row| {
            row.child(
                Text::Metric
                    .style(div())
                    .ml_auto()
                    .text_color(theme.muted_foreground)
                    .child(count.to_string()),
            )
        })
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::{TestAppContext, test::TestWindowExt as _};

    #[gpui_kit::test]
    fn sidebar_statuses_filter_exact_states_and_are_keyboard_navigable(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.update(|window, cx| {
            window.render_frame(cx);
            let queued = window.find("Queued").bounds();
            let types = window.find("file-type-disclosure").bounds();
            assert_eq!(types.left(), queued.left() + px(GAP + FOCUS_STROKE));
            assert!(types.right() < queued.right());
            window.click("Downloading", cx);
            window.render_frame(cx);
        });
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.filter.status()),
            StatusFilter::Downloading
        );
        assert!(view.read_with(cx, |view, _| {
            view.model
                .visible_downloads()
                .iter()
                .all(|row| row.status == Status::Active)
        }));
        cx.update(|window, cx| {
            window.press("down", cx);
            window.press("enter", cx);
            window.render_frame(cx);
        });
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.filter.status()),
            StatusFilter::Queued
        );
    }

    #[test]
    fn nonzero_counts_cover_every_state() {
        let app = AppModel::mock();
        let counts = status_counts(&app);
        assert_eq!(counts[0], app.total_count());
        assert_eq!(counts[1], app.active_count());
        assert_eq!(counts[1..].iter().sum::<usize>(), counts[0]);
    }
}
