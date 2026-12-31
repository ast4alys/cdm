//! Download row actions.
//!
//! The same command policy backs the row's `...` dropdown, its right-click
//! context menu, the toolbar, and the list key bindings. Every item maps onto
//! one daemon command; dispatch and desktop opening live in
//! [`super::commands`].

use gpui_kit::component::menu::{ContextMenuExt as _, PopupMenu, PopupMenuItem};
use gpui_kit::{
    Context, Element, InteractiveElement, ParentElement, Styled, WeakEntity, Window, prelude::*,
};

use super::RootView;
use super::commands::row_commands;

/// Wrap a row element in the shared right-click action menu.
pub(super) fn attach_row_menu<E>(
    element: E,
    view: WeakEntity<RootView>,
    row_id: u32,
) -> impl IntoElement
where
    E: InteractiveElement + ParentElement + Styled + Element + 'static,
{
    element.context_menu(move |menu, window, cx| {
        build_row_menu(view.clone(), row_id, menu, window, cx)
    })
}

/// Build the action menu for `row_id` from the current model. Called both by
/// the row context menu and by its `...` dropdown trigger, so both entry
/// points cannot drift apart.
pub(super) fn build_row_menu(
    view: WeakEntity<RootView>,
    row_id: u32,
    mut menu: PopupMenu,
    window: &mut Window,
    cx: &mut Context<PopupMenu>,
) -> PopupMenu {
    let Some((row, pending, ids)) = view
        .read_with(cx, |this, _| {
            let row = this.model.downloads.row(row_id)?.clone();
            let pending = this.pending_control(row_id).is_some();
            let ids = if this.is_row_selected(row_id) {
                this.selected_ids()
            } else {
                vec![row_id]
            };
            Some((row, pending, ids))
        })
        .ok()
        .flatten()
    else {
        return menu;
    };

    let categories = view
        .read_with(cx, |this, _| this.model.downloads.categories().to_vec())
        .unwrap_or_default();
    if !categories.is_empty() {
        let category_view = view.clone();
        let category_ids = ids.clone();
        menu = menu
            .submenu("Set category", window, cx, move |menu, _, _| {
                categories.iter().fold(menu, |menu, category| {
                    let category_id = category.id;
                    let ids = category_ids.clone();
                    let root = category_view.clone();
                    menu.item(PopupMenuItem::new(category.name.clone()).on_click(
                        move |_, window, cx| {
                            let _ = root.update(cx, |this, cx| {
                                this.assign_category(category_id, &ids, window, cx)
                            });
                        },
                    ))
                })
            })
            .separator();
    }
    if ids.len() > 1 {
        menu = menu.accessibility_label(format!("Actions for {} selected downloads", ids.len()));
        for (command, label, icon) in super::commands::BULK_COMMANDS {
            let enabled = view
                .read_with(cx, |this, _| {
                    ids.iter().any(|&id| this.bulk_enabled(id, command))
                })
                .unwrap_or(false);
            let view = view.clone();
            let ids = ids.clone();
            menu = menu.item(
                PopupMenuItem::new(label)
                    .icon(icon)
                    .disabled(!enabled)
                    .on_click(move |_, window, cx| {
                        let _ = view.update(cx, |this, cx| {
                            this.run_bulk_command(&ids, command, window, cx)
                        });
                    }),
            );
        }
        return menu;
    }

    menu = menu.accessibility_label(format!("Actions for {}", row.filename()));
    if matches!(
        row.status,
        crate::model::Status::Active | crate::model::Status::Queued
    ) {
        let root = view.clone();
        menu = menu.item(
            PopupMenuItem::new("Set speed limit…")
                .icon(gpui_kit::assets::IconName::Gauge)
                .disabled(pending)
                .on_click(move |_, window, cx| {
                    let _ = root.update(cx, |this, cx| this.open_speed_limit(row_id, window, cx));
                }),
        );
    }
    for item in row_commands(&row) {
        if item.separator_before {
            menu = menu.separator();
        }
        let command = item.command;
        let view = view.clone();
        let mut menu_item = PopupMenuItem::new(item.label)
            .icon(item.icon)
            .disabled(!item.enabled || pending)
            .on_click(move |_, window, cx| {
                if let Some(view) = view.upgrade() {
                    view.update(cx, |this, cx| {
                        this.run_row_command(row_id, command, window, cx);
                    });
                }
            });
        if item.danger {
            menu_item = menu_item.danger();
        }
        menu = menu.item(menu_item);
    }
    menu
}

#[cfg(test)]
mod tests {
    use crate::model::Status;
    use gpui_kit::test::{TestQueryExt as _, TestWindowExt as _};
    use gpui_kit::{Modifiers, TestAppContext};

    fn draw(cx: &mut gpui_kit::VisualTestContext) {
        cx.update(|window, cx| window.draw(cx).clear(cx));
    }

    fn find_label(
        cx: &mut gpui_kit::VisualTestContext,
        label: &str,
    ) -> Option<gpui_kit::Bounds<gpui_kit::Pixels>> {
        cx.update(|window, _| window.try_find_by_label(label).map(|found| found.bounds()))
    }

    fn click_label(cx: &mut gpui_kit::VisualTestContext, label: &str) {
        let at = find_label(cx, label)
            .unwrap_or_else(|| panic!("{label} is not rendered"))
            .center();
        cx.simulate_click(at, Modifiers::none());
        draw(cx);
    }

    fn click_last_label(cx: &mut gpui_kit::VisualTestContext, label: &str) {
        let mut matches = cx.update(|window, _| window.find_all_by_label(label));
        let at = matches
            .pop()
            .unwrap_or_else(|| panic!("{label} is not rendered"))
            .bounds()
            .center();
        cx.simulate_click(at, Modifiers::none());
        draw(cx);
    }

    #[gpui_kit::test]
    fn more_button_opens_the_menu_and_copy_url_uses_the_clipboard(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        let url = view.read_with(cx, |view, _| {
            view.model.downloads.row(2).expect("mock row").url.clone()
        });

        let click_at = cx
            .debug_bounds("more-2")
            .expect("row action button is rendered")
            .center();
        cx.simulate_click(click_at, Modifiers::none());
        draw(cx);
        assert!(
            find_label(cx, "Copy URL").is_some(),
            "the menu should open from the row button"
        );

        click_label(cx, "Copy URL");
        assert!(
            find_label(cx, "Copy URL").is_none(),
            "choosing an item should close the menu"
        );
        assert_eq!(
            cx.read_from_clipboard()
                .and_then(|item| item.text())
                .as_deref(),
            Some(url.as_str())
        );
    }

    #[gpui_kit::test]
    fn pause_from_the_row_menu_is_optimistic(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        cx.update(|window, cx| window.click(("select-download", 1u32), cx));

        let click_at = cx
            .debug_bounds("more-2")
            .expect("row action button is rendered")
            .center();
        cx.simulate_click(click_at, Modifiers::none());
        draw(cx);
        click_last_label(cx, "Pause");

        assert_eq!(
            view.read_with(cx, |view, _| view
                .model
                .downloads
                .row(2)
                .unwrap()
                .status
                .clone()),
            Status::Paused
        );
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);

        cx.update(|window, cx| window.click(("primary-row-action", 2u32), cx));
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.row(2).unwrap().status == Status::Active
        }));
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);
    }

    #[gpui_kit::test]
    fn undo_restores_a_list_removal(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        let more = cx.debug_bounds("more-1").unwrap();
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);
        click_label(cx, "Remove from list");
        assert!(cx.debug_bounds("more-1").is_none());
        click_label(cx, "Undo");
        assert!(cx.debug_bounds("more-1").is_some());
        assert!(view.read_with(cx, |view, _| view.model.downloads.row(1).is_some()));
    }

    #[gpui_kit::test]
    fn row_delete_requires_confirmation(cx: &mut TestAppContext) {
        use crate::model::Dialog;

        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        let more = cx.debug_bounds("more-2").expect("more button is rendered");
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);
        click_label(cx, "Show details");
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::Details)
        }));

        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(!view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::Details)
        }));

        let more = cx.debug_bounds("more-1").expect("more button is rendered");
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);
        click_label(cx, "Delete file");
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::DeleteConfirm)
        }));

        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(!view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::DeleteConfirm)
        }));
        assert!(view.read_with(cx, |view, _| view.model.downloads.row(1).is_some()));

        let more = cx.debug_bounds("more-1").expect("more button is rendered");
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);
        click_label(cx, "Delete file");
        click_label(cx, "Move to Trash");
        assert!(view.read_with(cx, |view, _| view.model.downloads.row(1).is_none()));
    }

    #[gpui_kit::test]
    fn right_click_targets_the_checked_rows_or_the_unchecked_row(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        cx.update(|window, cx| {
            window.click(("select-download", 1u32), cx);
            window.click(("select-download", 3u32), cx);
        });
        let right_click = |cx: &mut gpui_kit::VisualTestContext, selector| {
            let at = cx.debug_bounds(selector).expect("row is rendered").center();
            cx.simulate_mouse_down(at, gpui_kit::MouseButton::Right, Modifiers::none());
            cx.simulate_mouse_up(at, gpui_kit::MouseButton::Right, Modifiers::none());
            draw(cx);
            draw(cx);
        };
        right_click(cx, "download-1");
        assert!(find_label(cx, "Actions for 2 selected downloads").is_some());
        assert_eq!(
            view.read_with(cx, |view, _| view.selected_ids()),
            vec![1, 3]
        );
        cx.simulate_keystrokes("escape");
        draw(cx);

        right_click(cx, "download-2");
        assert!(find_label(cx, "Show details").is_some());
        assert!(find_label(cx, "Open folder").is_none());
        assert_eq!(
            view.read_with(cx, |view, _| view.selected_ids()),
            vec![1, 3]
        );

        cx.simulate_click(
            gpui_kit::point(gpui_kit::px(2.), gpui_kit::px(2.)),
            Modifiers::none(),
        );
        draw(cx);
        assert!(find_label(cx, "Show details").is_none());
    }

    #[gpui_kit::test]
    fn row_menu_item_dispatches_and_outside_click_dismisses(cx: &mut gpui_kit::TestAppContext) {
        use crate::model::Dialog;

        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        let more = cx.debug_bounds("more-1").expect("more button is rendered");
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);

        assert!(find_label(cx, "Open folder").is_some());
        click_label(cx, "Show details");
        view.read_with(cx, |view, _| {
            assert!(view.model.downloads.dialogs.is_open(Dialog::Details));
        });
        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(!view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::Details)
        }));

        let more = cx.debug_bounds("more-1").expect("more button is rendered");
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);
        let outside = cx
            .debug_bounds("action-add")
            .expect("add action is rendered");
        cx.simulate_mouse_down(
            outside.center(),
            gpui_kit::MouseButton::Left,
            Modifiers::none(),
        );
        cx.simulate_mouse_up(
            outside.center(),
            gpui_kit::MouseButton::Left,
            Modifiers::none(),
        );
        draw(cx);
        assert!(find_label(cx, "Show details").is_none());
    }

    #[gpui_kit::test]
    fn escape_restores_focus_to_the_row_action_trigger(cx: &mut gpui_kit::TestAppContext) {
        let (_, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        let more = cx.debug_bounds("more-2").expect("more button is rendered");
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);
        assert!(find_label(cx, "Copy URL").is_some());

        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(find_label(cx, "Copy URL").is_none());
        assert_eq!(
            cx.update(|window, _| window.find(("more", 2u32)).focused()),
            Some(true),
            "dismissing the menu should return focus to its trigger"
        );
    }

    #[gpui_kit::test]
    fn escape_action_closes_the_row_menu(cx: &mut gpui_kit::TestAppContext) {
        let (_, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        let more = cx.debug_bounds("more-2").expect("more button is rendered");
        cx.simulate_click(more.center(), Modifiers::none());
        draw(cx);
        assert!(find_label(cx, "Copy URL").is_some());

        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(find_label(cx, "Copy URL").is_none());
    }
}
