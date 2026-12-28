use super::components::ButtonLabel as _;
use crate::model::{DownloadSort, StatusFilter};
use gpui_kit::assets::IconName;
use gpui_kit::component::{
    ActiveTheme as _,
    button::ButtonVariants as _,
    input::InputState,
    menu::{DropdownMenu as _, PopupMenu, PopupMenuItem},
};
use gpui_kit::{Context, Entity, FocusHandle, SharedString, WeakEntity, div, prelude::*, px};

use super::commands::{RowCommand, command_enabled};
use super::{RootView, actions, components, tokens::*};

pub(super) fn title(status: StatusFilter) -> &'static str {
    if status == StatusFilter::All {
        "All downloads"
    } else {
        status.label()
    }
}

pub(super) fn topbar(
    view: &RootView,
    search_input: &Entity<InputState>,
    main_width: f32,
    client_width: f32,
    cx: &mut Context<RootView>,
) -> impl IntoElement {
    let compact = main_width < COMPACT_AT;
    let search_expanded = compact && view.search_expanded;
    let needs_drawer = client_width < DRAWER_AT;
    let sort = view.model.downloads.sort();
    let sort_value = sort.button_label().unwrap_or("Newest");
    let sort_label = SharedString::from(format!("Sort downloads: {sort_value}"));
    let sort_trigger = if compact {
        components::icon_target(
            "action-sort",
            IconName::ArrowDownWideNarrow,
            sort_label,
            false,
        )
    } else {
        components::button("action-sort")
            .ghost()
            .icon(IconName::ArrowDownWideNarrow)
            .caption(sort_value)
            .accessibility_label(sort_label.clone())
            .tooltip(sort_label)
    };
    let weak = cx.entity().downgrade();
    let selected = view.selected_ids();
    let batch_pause: Vec<_> = selected
        .iter()
        .copied()
        .filter(|&id| {
            view.pending_control(id).is_none()
                && command_enabled(view.model.downloads.row(id), RowCommand::Pause)
        })
        .collect();
    let heading = if selected.is_empty() {
        title(view.model.downloads.filter.status()).to_owned()
    } else {
        format!("{} selected", selected.len())
    };
    div()
        .id("topbar")
        .debug_selector(|| "topbar".into())
        .h(px(TOOLBAR))
        .flex_shrink_0()
        .flex()
        .items_center()
        .gap(px(GAP))
        .px(px(INSET))
        .bg(cx.theme().table)
        .when(needs_drawer, |bar| {
            bar.child(navigation_button(&view.drawer_trigger, cx))
        })
        .when(!search_expanded, |bar| {
            bar.child(
                Text::Title
                    .style(div())
                    .min_w_0()
                    .flex_1()
                    .truncate()
                    .child(heading),
            )
        })
        .when(!batch_pause.is_empty(), |bar| {
            bar.child(
                div().debug_selector(|| "action-pause".into()).child(
                    components::icon_target(
                        "action-pause",
                        IconName::Pause,
                        "Pause selected",
                        false,
                    )
                    .on_click(cx.listener(move |this, _, window, cx| {
                        for &id in &batch_pause {
                            this.run_row_command(id, RowCommand::Pause, window, cx);
                        }
                    })),
                ),
            )
        })
        .when(
            search_expanded || (!compact && selected.is_empty()),
            |bar| {
                bar.child(
                    div()
                        .min_w_0()
                        .flex_1()
                        .when(!compact, |field| {
                            field.min_w(px(SEARCH_MIN)).max_w(px(SEARCH_MAX))
                        })
                        .child(
                            components::input("search", search_input)
                                .cleanable(true)
                                .prefix(IconName::Search),
                        ),
                )
            },
        )
        .when(compact && !search_expanded && selected.is_empty(), |bar| {
            bar.child(
                components::icon_target("open-search", IconName::Search, "Search downloads", false)
                    .on_click(cx.listener(|this, _, window, cx| this.focus_search(window, cx))),
            )
        })
        .when(!search_expanded, |bar| {
            bar.child(
                div()
                    .debug_selector(|| "action-sort".into())
                    .child(sort_trigger.dropdown_menu(move |menu, _, _| {
                        build_sort_menu(menu, weak.clone(), sort)
                    })),
            )
        })
        .child(
            div().debug_selector(|| "action-add".into()).child(
                components::button("add-download")
                    .primary()
                    .icon(IconName::Plus)
                    .caption(if client_width < SHORT_ADD_AT {
                        "Add"
                    } else {
                        "Add download"
                    })
                    .accessibility_label("Add download")
                    .tooltip("Add download")
                    .on_click(cx.listener(|this, _, window, cx| {
                        this.on_add_download(&actions::AddDownload, window, cx)
                    })),
            ),
        )
}

pub(super) fn navigation_button(
    focus: &FocusHandle,
    cx: &mut Context<RootView>,
) -> impl IntoElement {
    components::icon_target("navigation", IconName::Menu, "Navigation", false)
        .track_focus(focus)
        .on_click(cx.listener(|this, _, window, cx| this.toggle_drawer(window, cx)))
}

fn build_sort_menu(
    mut menu: PopupMenu,
    view: WeakEntity<RootView>,
    current: DownloadSort,
) -> PopupMenu {
    menu = menu.accessibility_label("Sort downloads");
    for sort in DownloadSort::ALL {
        let item_view = view.clone();
        menu = menu.item(
            PopupMenuItem::new(sort.label())
                .checked(sort == current)
                .on_click(move |_, _, cx| {
                    if let Some(view) = item_view.upgrade() {
                        view.update(cx, |this, cx| this.set_sort(sort, cx));
                    }
                }),
        );
    }
    menu
}

#[cfg(test)]
mod tests {
    use crate::model::MAX_SEARCH_CHARS;
    use gpui_kit::test::{TestQueryExt as _, TestWindowExt as _};
    use gpui_kit::{ClipboardItem, Modifiers, TestAppContext};

    fn draw(cx: &mut gpui_kit::VisualTestContext) {
        cx.update(|window, cx| window.render_frame(cx));
    }

    fn click_menu_item(cx: &mut gpui_kit::VisualTestContext, label: &str) {
        let at = cx.update(|window, _| {
            window
                .within("popup-menu")
                .find_by_label(label)
                .bounds()
                .center()
        });
        cx.simulate_click(at, Modifiers::none());
        draw(cx);
    }

    fn click_sidebar_item(cx: &mut gpui_kit::VisualTestContext, label: &str) {
        let at = cx.update(|window, _| {
            window
                .within("sidebar")
                .find_by_label(label)
                .bounds()
                .center()
        });
        cx.simulate_click(at, Modifiers::none());
        draw(cx);
    }

    #[gpui_kit::test]
    fn sidebar_settings_opens_editable_settings(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        click_sidebar_item(cx, "Settings");
        assert!(view.read_with(cx, |view, _| view.settings_open));
        assert!(cx.debug_bounds("settings-save").is_some());
    }

    #[gpui_kit::test]
    fn toolbar_actions_follow_the_selected_row(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        let row = cx.debug_bounds("download-2").expect("active row");
        cx.simulate_click(row.center(), Modifiers::none());
        draw(cx);
        cx.update(|window, cx| window.click("action-pause", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .row(2)
                .expect("row")
                .status
                .clone()),
            crate::model::Status::Paused
        );
    }

    #[gpui_kit::test]
    fn topbar_shows_add_and_sort_and_hides_idle_batch_actions(cx: &mut TestAppContext) {
        let (_, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        assert!(cx.debug_bounds("action-add").is_some());
        assert!(cx.debug_bounds("action-sort").is_some());
        assert!(cx.debug_bounds("action-pause").is_none());
    }

    #[gpui_kit::test]
    fn type_filter_composes_with_search_and_sidebar(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        cx.update(|window, cx| window.click("file-type-disclosure", cx));
        draw(cx);
        click_sidebar_item(cx, "Videos");
        assert_eq!(
            view.read_with(cx, |view, _| {
                view.model
                    .visible_downloads()
                    .iter()
                    .map(|row| row.id)
                    .collect::<Vec<_>>()
            }),
            vec![2, 9]
        );

        cx.update(|window, cx| window.click("search", cx));
        cx.update(|window, cx| window.input("documentary", cx));
        draw(cx);
        assert_eq!(view.read_with(cx, |view, _| view.model.visible_count()), 1);

        click_sidebar_item(cx, "Completed");
        assert_eq!(view.read_with(cx, |view, _| view.model.visible_count()), 0);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.filter.file_type()),
            crate::model::FileTypeFilter::Videos
        );
    }

    #[gpui_kit::test]
    fn sort_menu_applies_named_size_and_default_orders(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        cx.update(|window, cx| window.click("action-sort", cx));
        draw(cx);
        click_menu_item(cx, "Name (A → Z)");
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.sort()),
            crate::model::DownloadSort::NameAscending
        );
        assert_eq!(
            view.read_with(cx, |view, _| view.model.visible_downloads()[0].id),
            7
        );
        assert!(cx.update(|window, _| {
            window
                .try_find_by_label("Sort downloads: Name A–Z")
                .is_some()
        }));

        cx.update(|window, cx| window.click("action-sort", cx));
        draw(cx);
        click_menu_item(cx, "Size (Largest first)");
        assert_eq!(
            view.read_with(cx, |view, _| view.model.visible_downloads()[0].id),
            9
        );

        cx.update(|window, cx| window.click("action-sort", cx));
        draw(cx);
        click_menu_item(cx, "Newest first (default)");
        assert_eq!(
            view.read_with(cx, |view, _| view.model.visible_downloads()[0].id),
            1
        );
    }

    #[gpui_kit::test]
    fn search_input_filters_clears_and_pastes(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        cx.update(|window, cx| window.click("search", cx));
        cx.update(|window, cx| window.input("report", cx));
        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .filter
                .search()
                .to_string()),
            "report"
        );

        cx.update(|window, cx| window.press("escape", cx));
        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .filter
                .search()
                .to_string()),
            ""
        );

        cx.write_to_clipboard(ClipboardItem::new_string("clipboard search".to_string()));
        cx.update(|window, cx| window.press("ctrl-v", cx));
        cx.run_until_parked();
        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .filter
                .search()
                .to_string()),
            "clipboard search"
        );
    }

    #[gpui_kit::test]
    fn search_input_caps_at_the_model_limit(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        cx.update(|window, cx| window.click("search", cx));

        let long = "x".repeat(MAX_SEARCH_CHARS + 40);
        cx.update(|window, cx| window.input(&long, cx));

        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .filter
                .search()
                .chars()
                .count()),
            MAX_SEARCH_CHARS
        );
        let value = cx.update(|window, _| {
            window
                .find("search")
                .value()
                .unwrap_or_default()
                .to_string()
        });
        assert_eq!(value.chars().count(), MAX_SEARCH_CHARS);
    }

    #[gpui_kit::test]
    fn shortcuts_open_add_and_focus_search(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        cx.update(|window, cx| window.click("search", cx));
        // Move focus away from the field, then prove the shortcut brings it
        // back.
        cx.update(|window, cx| window.press("tab", cx));
        cx.update(|window, cx| window.press("ctrl-f", cx));
        assert_eq!(
            cx.update(|window, _| window.find("search").focused()),
            Some(true)
        );

        cx.update(|window, cx| window.press("ctrl-n", cx));
        draw(cx);
        assert!(view.read_with(cx, |view, _| {
            view.model
                .downloads
                .dialogs
                .is_open(crate::model::Dialog::AddDownload)
        }));
    }
}
