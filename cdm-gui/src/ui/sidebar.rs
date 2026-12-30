//! Status and category navigation.

use crate::model::{AppModel, Status, StatusFilter};
use gpui_kit::assets::IconName;
use gpui_kit::component::{ActiveTheme as _, Icon};
use gpui_kit::{Context, IntoElement, Role, TestSupportExt as _, Window, div, prelude::*, px};

use super::toolbar::title;
use super::{RootView, actions, components, tokens::*};

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum SidebarTarget {
    Status(StatusFilter),
    Category(Option<u32>),
    ManageQueues,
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
    let selected_status = filter.status();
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
                        title(status).into(),
                        icon,
                        Some(count),
                        active,
                        focused && cursor == target,
                        matches!(status, StatusFilter::Failed | StatusFilter::Canceled),
                        cx,
                    )
                    .on_click(cx.listener(move |this, _, window, cx| {
                        this.activate_sidebar_target(target, window, cx);
                    }))
                    .test_support()
                }))
                .when(!view.model.downloads.categories().is_empty(), |panel| {
                    let selected = filter.category();
                    panel
                        .child(
                            Text::Help
                                .style(div())
                                .mt_4()
                                .px_2()
                                .text_color(cx.theme().muted_foreground)
                                .child("Categories"),
                        )
                        .children(
                            std::iter::once((None, "All categories"))
                                .chain(
                                    view.model.downloads.categories().iter().map(|category| {
                                        (Some(category.id), category.name.as_str())
                                    }),
                                )
                                .map(|(id, label)| {
                                    let target = SidebarTarget::Category(id);
                                    let active = !active_settings && selected == id;
                                    nav_row(
                                        label.to_owned().into(),
                                        IconName::Folder,
                                        Some(view.model.category_count(id)),
                                        active && id.is_some(),
                                        focused && cursor == target,
                                        false,
                                        cx,
                                    )
                                    .id(("category", id.unwrap_or_default()))
                                    .aria_selected(active)
                                    .when(active && id.is_some(), |row| {
                                        row.bg(cx.theme().selection.opacity(0.45))
                                    })
                                    .on_click(cx.listener(move |this, _, window, cx| {
                                        this.activate_sidebar_target(target, window, cx)
                                    }))
                                    .test_support()
                                }),
                        )
                }),
        )
        .child(
            div()
                .p(px(INSET))
                .flex()
                .flex_col()
                .gap_1()
                .child(
                    nav_row(
                        "Manage queues".into(),
                        IconName::ListOrdered,
                        None,
                        false,
                        focused && cursor == SidebarTarget::ManageQueues,
                        false,
                        cx,
                    )
                    .on_click(cx.listener(|this, _, window, cx| {
                        this.activate_sidebar_target(SidebarTarget::ManageQueues, window, cx);
                    }))
                    .test_support(),
                )
                .child(
                    nav_row(
                        "Settings".into(),
                        IconName::Settings,
                        None,
                        active_settings,
                        focused && cursor == SidebarTarget::Settings,
                        false,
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
    label: gpui_kit::SharedString,
    icon: IconName,
    count: Option<usize>,
    active: bool,
    focused: bool,
    quiet_count: bool,
    cx: &Context<RootView>,
) -> gpui_kit::Stateful<gpui_kit::Div> {
    let theme = cx.theme();
    let hover = theme.table_hover;
    let debug_label = label.clone();
    components::focus_ring(Text::Body.style(div()), cx, focused)
        .id(label.clone())
        .relative()
        .flex()
        .items_center()
        .h(px(CONTROL))
        .gap(px(GAP))
        .px(px(GAP))
        .rounded(px(BADGE_RADIUS))
        .role(Role::Button)
        .aria_label(label.clone())
        .aria_selected(active)
        .debug_selector(move || debug_label.to_string())
        .hover(move |row| row.bg(hover))
        .when(active, |row| row.bg(theme.selection))
        .child(Icon::new(icon).size(px(ICON)).flex_shrink_0())
        .child(div().min_w_0().truncate().child(label))
        .when_some(
            count.filter(|&count| count > 0 || active || icon == IconName::Folder),
            |row, count| {
                row.child(
                    Text::Metric
                        .style(div())
                        .ml_auto()
                        .text_color(if quiet_count || count == 0 {
                            theme.muted_foreground
                        } else {
                            theme.foreground
                        })
                        .child(count.to_string()),
                )
            },
        )
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::{TestAppContext, test::TestWindowExt as _};

    #[gpui_kit::test]
    fn categories_filter_rows_and_clear_with_all_categories(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.update(|window, cx| window.render_frame(cx));
        cx.update(|window, cx| window.click(("category", 1u32), cx));
        cx.update(|window, cx| window.render_frame(cx));
        assert_eq!(view.read_with(cx, |view, _| view.model.visible_count()), 2);
        cx.update(|window, cx| window.click(("category", 0u32), cx));
        assert_eq!(view.read_with(cx, |view, _| view.model.visible_count()), 10);
    }

    #[gpui_kit::test]
    fn sidebar_statuses_filter_exact_states_and_are_keyboard_navigable(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        cx.update(|window, cx| {
            window.render_frame(cx);
            assert!(window.try_find("file-type-disclosure").is_none());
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
