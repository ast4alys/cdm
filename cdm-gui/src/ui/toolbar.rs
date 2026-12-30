use super::components::ButtonLabel as _;
use crate::model::{DownloadSort, FileTypeFilter, StatusFilter};
use gpui_kit::assets::IconName;
use gpui_kit::component::{
    ActiveTheme as _, Disableable as _, StyledExt as _,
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
    let file_type = view.model.downloads.filter.file_type();
    let sort_label = SharedString::from(format!(
        "Sort and filter downloads: {sort_value} · {}",
        file_type.label()
    ));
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
            .caption(if file_type == FileTypeFilter::AllTypes {
                sort_value
            } else {
                file_type.label()
            })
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
    if selected.len() > 1 {
        return div()
            .id("bulk-actions")
            .debug_selector(|| "topbar".into())
            .h(px(TOOLBAR))
            .flex_shrink_0()
            .h_flex()
            .gap_1()
            .px_2()
            .bg(cx.theme().table)
            .when(needs_drawer, |bar| {
                bar.child(navigation_button(&view.drawer_trigger, cx))
            })
            .child(
                Text::Body
                    .style(div())
                    .flex_1()
                    .min_w_0()
                    .truncate()
                    .child(heading),
            )
            .children(
                super::commands::BULK_COMMANDS.map(|(command, label, icon)| {
                    let ids = selected.clone();
                    let count = view.bulk_targets(&ids, command).count();
                    let caption = if count > 0 && count < ids.len() {
                        SharedString::from(format!("{label} ({count})"))
                    } else {
                        SharedString::from(label)
                    };
                    let button = if main_width >= TABLE_WIDE_AT {
                        components::button(label)
                            .ghost()
                            .icon(icon)
                            .caption(caption.clone())
                            .accessibility_label(caption.clone())
                            .tooltip(caption)
                    } else {
                        components::icon_target(label, icon, caption, false)
                    };
                    button
                        .disabled(count == 0)
                        .on_click(cx.listener(move |this, _, window, cx| {
                            this.run_bulk_command(&ids, command, window, cx)
                        }))
                }),
            )
            .child(
                components::icon_target("clear-selection", IconName::X, "Clear selection", false)
                    .on_click(cx.listener(|this, _, window, cx| {
                        this.clear_selection();
                        this.list_focus.focus(window, cx);
                        cx.notify();
                    })),
            );
    }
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
            bar.child(div().debug_selector(|| "action-sort".into()).child(
                sort_trigger.dropdown_menu(move |menu, window, cx| {
                    build_sort_menu(menu, weak.clone(), sort, file_type, window, cx)
                }),
            ))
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
    file_type: FileTypeFilter,
    window: &mut gpui_kit::Window,
    cx: &mut Context<PopupMenu>,
) -> PopupMenu {
    menu = menu.accessibility_label("Sort and filter downloads");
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
    menu.separator()
        .submenu("File type", window, cx, move |menu, _, _| {
            FileTypeFilter::ALL.into_iter().fold(menu, |menu, filter| {
                let view = view.clone();
                menu.item(
                    PopupMenuItem::new(filter.label())
                        .checked(file_type == filter)
                        .on_click(move |_, _, cx| {
                            if let Some(view) = view.upgrade() {
                                view.update(cx, |this, cx| this.set_file_type_filter(filter, cx));
                            }
                        }),
                )
            })
        })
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

        cx.update(|window, cx| window.click(("select-download", 2u32), cx));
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
    fn bulk_actions_count_eligible_selected_rows(cx: &mut TestAppContext) {
        use super::RowCommand;
        use crate::model::{DownloadRow, Status};

        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            let statuses = [
                Status::Error,
                Status::Expired,
                Status::Done,
                Status::Done,
                Status::Canceled,
            ];
            let rows = statuses
                .into_iter()
                .enumerate()
                .map(|(index, status)| {
                    DownloadRow::new(
                        index as u32 + 1,
                        0,
                        "https://example.com/file",
                        "/tmp/file",
                        status,
                        0.0,
                    )
                })
                .collect();
            view.model.downloads.set_rows(rows);
            view.model.downloads.select_visible();
            cx.notify();
        });
        draw(cx);
        view.read_with(cx, |view, _| {
            let ids = view.selected_ids();
            assert_eq!(ids.len(), 5);
            assert_eq!(view.bulk_targets(&ids, RowCommand::Retry).count(), 2);
            assert_eq!(view.bulk_targets(&ids, RowCommand::OpenFolder).count(), 2);
            assert_eq!(view.bulk_targets(&ids, RowCommand::Pause).count(), 0);
            assert_eq!(view.bulk_targets(&ids, RowCommand::Resume).count(), 0);
            assert_eq!(view.bulk_targets(&ids, RowCommand::Remove).count(), 5);
        });
        cx.update(|window, _| {
            assert!(window.find_by_label("Retry (2)").bounds().size.width > gpui_kit::px(0.));
            assert!(window.try_find_by_label("Open folder (2)").is_some());
            assert!(window.try_find_by_label("Pause").is_some());
            assert!(window.try_find_by_label("Resume / Start").is_some());
            assert!(window.try_find_by_label("Remove (5)").is_none());
        });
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

        cx.update(|window, cx| window.click("action-sort", cx));
        draw(cx);
        click_menu_item(cx, "File type");
        let videos = cx.update(|window, _| window.find_by_label("Videos").bounds().center());
        cx.simulate_click(videos, Modifiers::none());
        draw(cx);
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
                .try_find_by_label("Sort and filter downloads: Name A–Z · All types")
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
