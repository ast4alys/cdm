//! The virtualized download list: the product's main surface.
//!
//! Rows are heterogeneous rich rows (file marker, name and metadata, progress,
//! status, and actions), so the list uses `v_virtual_list` rather than a data
//! grid. Only the visible range is built each frame; selection is held by
//! download ID in the model, so filtering and refresh never lose it.

use std::{fmt::Write as _, rc::Rc};

use crate::model::{AppModel, DownloadRow, Status, format_bytes, format_eta};
use gpui_kit::assets::IconName;
use gpui_kit::component::Icon;
use gpui_kit::component::{
    ActiveTheme as _, Sizable as _, StyledExt as _, VirtualListScrollHandle,
    button::{Button, ButtonVariants as _},
    h_flex,
    label::Label,
    menu::DropdownMenu as _,
    progress::Progress,
    tag::Tag,
    v_flex, v_virtual_list,
};
use gpui_kit::{
    AnyElement, Context, FocusHandle, FontWeight, IntoElement, ParentElement, Pixels, Role,
    Stateful, StatefulInteractiveElement as _, Styled, WeakEntity, Window, div, prelude::*, px,
    rems, size,
};

use super::{RootView, actions, menu, tokens};

/// Height of one list slot. It is fixed so the virtual list can lay out and
/// scroll without measuring every item; the visible row surface is inset by
/// the list's vertical rhythm, and all inner spacing uses rem-based steps.
const ROW_SLOT_REMS: f32 = 5.5;
const ROW_SURFACE_REMS: f32 = 5.0;
const STATUS_LANE_REMS: f32 = 6.75;
const ACTION_LANE_REMS: f32 = 2.0;

/// The scrollable download list.
pub(super) fn download_list(
    model: &AppModel,
    focus: &FocusHandle,
    scroll: &VirtualListScrollHandle,
    window: &Window,
    cx: &mut Context<RootView>,
) -> Stateful<gpui_kit::Div> {
    let rows = model.visible_downloads();
    let visible: Vec<u32> = rows.iter().map(|row| row.id).collect();
    let empty = visible.is_empty();
    let selected = model.downloads.selected_id();
    let row_height = rems(ROW_SLOT_REMS).to_pixels(window.rem_size());
    let surface_height = rems(ROW_SURFACE_REMS).to_pixels(window.rem_size());
    // The list only measures slot height; width comes from the container, so
    // the zero-width placeholder is not product geometry.
    let item_sizes = Rc::new(
        visible
            .iter()
            .map(|_| size(px(0.), row_height))
            .collect::<Vec<_>>(),
    );
    let ids = Rc::new(visible);
    let view = cx.entity().downgrade();
    let focus_ring = cx.theme().ring;
    let transparent_border = cx.theme().border.opacity(0.);

    let list = v_virtual_list(
        cx.entity(),
        "download-list-items",
        item_sizes,
        move |this, range, window, cx| {
            let view = view.clone();
            range
                .filter_map(|ix| {
                    let id = *ids.get(ix)?;
                    let row = this.model.downloads.row(id)?;
                    Some(row_view(
                        row,
                        this.pending_control(id),
                        selected == Some(id),
                        surface_height,
                        &view,
                        window,
                        cx,
                    ))
                })
                .collect::<Vec<_>>()
        },
    )
    .track_scroll(scroll)
    .size_full();

    div()
        .id("download-list")
        .v_flex()
        .flex_1()
        .min_h_0()
        .border_1()
        .border_color(transparent_border)
        .track_focus(focus)
        .tab_stop(true)
        .key_context(actions::LIST_CONTEXT)
        .role(Role::List)
        .focus_visible(move |style| style.border_color(focus_ring))
        .debug_selector(|| "download-list".to_string())
        .on_action(cx.listener(|this, _: &actions::ListNext, window, cx| {
            this.step_list(1, window, cx);
        }))
        .on_action(cx.listener(|this, _: &actions::ListPrev, window, cx| {
            this.step_list(-1, window, cx);
        }))
        .on_action(cx.listener(|this, _: &actions::ListFirst, window, cx| {
            this.select_list_index(0, window, cx);
        }))
        .on_action(cx.listener(|this, _: &actions::ListLast, window, cx| {
            this.select_list_index(usize::MAX, window, cx);
        }))
        .on_action(cx.listener(|this, _: &actions::ListActivate, window, cx| {
            this.activate_selected_row(window, cx);
        }))
        .when(empty, |element| {
            element.child(empty_state(model.connected, cx))
        })
        .when(!empty, |element| element.child(list))
}

fn row_view(
    row: &DownloadRow,
    pending: Option<crate::model::TransferControl>,
    selected: bool,
    row_height: Pixels,
    view: &WeakEntity<RootView>,
    window: &mut Window,
    cx: &mut Context<RootView>,
) -> AnyElement {
    let row_id = row.id;
    let name = row.filename().to_string();
    let meta = meta_line(row);
    let extension = file_extension(row);
    let selected_background = cx.theme().list_active;
    let selected_border = cx.theme().list_active_border;
    let transparent_border = cx.theme().border.opacity(0.0);
    let hover_background = cx.theme().list_hover;
    let hover_border = cx.theme().border.opacity(0.65);
    let muted_foreground = cx.theme().muted_foreground;
    let file_tint = file_kind(row).tint(cx);
    let radius = cx.theme().radius;
    let menu_view = view.clone();
    let menu_label = format!("Actions for {name}");
    // Stable per-row focus target for the actions button. The dropdown restores
    // this handle on dismissal, so Escape returns focus to its trigger.
    let trigger_focus = window
        .use_keyed_state(("more-focus", row_id), cx, |_, cx| cx.focus_handle())
        .read(cx)
        .clone();
    let menu_focus = trigger_focus.clone();

    let row_element = h_flex()
        .id(("download-row", row_id))
        .w_full()
        .min_w_0()
        .h(row_height)
        .my_0p5()
        .mx_3()
        .px_3()
        .gap_3()
        .rounded(radius)
        .border_1()
        .border_color(if selected {
            selected_border
        } else {
            transparent_border
        })
        .role(Role::ListItem)
        .aria_selected(selected)
        .debug_selector(move || format!("download-{row_id}"))
        .when(selected, |element| element.bg(selected_background))
        .when(!selected, |element| {
            element.hover(move |style| style.bg(hover_background).border_color(hover_border))
        })
        .on_click(
            cx.listener(move |this, event: &gpui_kit::ClickEvent, window, cx| {
                this.select_row(row_id, window, cx);
                if event.click_count() == 2 {
                    this.activate_selected_row(window, cx);
                }
            }),
        )
        .child(file_marker(extension, file_tint, radius))
        .child(
            v_flex()
                .flex_1()
                .min_w_0()
                .justify_center()
                .gap_0p5()
                .child(
                    Label::new(name)
                        .text_base()
                        .font_weight(FontWeight::MEDIUM)
                        .truncate(),
                )
                .child(
                    Label::new(meta)
                        .id(("download-subtitle", row_id))
                        .text_sm()
                        .text_color(muted_foreground)
                        .truncate(),
                )
                .when(shows_progress(row), |element| {
                    element.child(progress_lane(row, cx))
                }),
        )
        .child(
            h_flex()
                .flex_shrink_0()
                .items_center()
                .gap_2()
                .child(
                    div()
                        .id(("status-pill", row_id))
                        .debug_selector(move || format!("status-{row_id}"))
                        .w(rems(STATUS_LANE_REMS))
                        .flex()
                        .justify_end()
                        .flex_shrink_0()
                        .child(status_tag(row, pending, cx)),
                )
                .child(
                    div()
                        .id(("more-slot", row_id))
                        .debug_selector(move || format!("more-{row_id}"))
                        .w(rems(ACTION_LANE_REMS))
                        .flex()
                        .justify_center()
                        .flex_shrink_0()
                        .child(
                            Button::new(("more", row_id))
                                .ghost()
                                .small()
                                .icon(IconName::Ellipsis)
                                .tooltip("Download actions")
                                .accessibility_label(menu_label)
                                .track_focus(&trigger_focus)
                                .dropdown_menu(move |menu, window, cx| {
                                    menu::build_row_menu(
                                        menu_view.clone(),
                                        row_id,
                                        menu,
                                        window,
                                        cx,
                                    )
                                    .action_context(menu_focus.clone())
                                }),
                        ),
                ),
        );

    menu::attach_row_menu(row_element, view.clone(), row_id).into_any_element()
}

/// A category-tinted file marker. The extension stays readable while the soft
/// fill makes media, archives, and installers distinguishable at a glance.
fn file_marker(extension: String, tint: tokens::Tint, radius: Pixels) -> impl IntoElement {
    div()
        .flex_shrink_0()
        .size(rems(2.75))
        .flex()
        .items_center()
        .justify_center()
        .rounded(radius)
        .border_1()
        .border_color(tint.border)
        .bg(tint.background)
        .text_color(tint.foreground)
        .child(
            Label::new(extension)
                .text_xs()
                .font_weight(FontWeight::SEMIBOLD)
                .text_color(tint.foreground),
        )
}

fn raw_file_extension(row: &DownloadRow) -> &str {
    row.filename()
        .rsplit_once('.')
        .map(|(_, extension)| extension.trim_matches('.'))
        .unwrap_or_default()
}

fn file_kind(row: &DownloadRow) -> tokens::FileKind {
    tokens::FileKind::from_extension(raw_file_extension(row))
}

fn file_extension(row: &DownloadRow) -> String {
    let extension = raw_file_extension(row).to_ascii_uppercase();
    if extension.is_empty() {
        "FILE".to_string()
    } else {
        extension.chars().take(4).collect()
    }
}

fn meta_line(row: &DownloadRow) -> String {
    let total = format_bytes(row.total_bytes);
    match &row.status {
        Status::Active => {
            let mut subtitle = format!(
                "{} of {} · {}/s",
                format_bytes(row.bytes_received),
                total,
                format_bytes(row.speed_bps)
            );
            if let Some(seconds) = row.active_eta_seconds() {
                let _ = write!(subtitle, " · {} left", format_eta(seconds));
            }
            subtitle
        }
        Status::Paused => format!("{} of {} · paused", format_bytes(row.bytes_received), total),
        Status::Done => {
            if row.total_bytes == 0 {
                "Completed".to_string()
            } else {
                format!("{total} · completed")
            }
        }
        Status::Error => {
            if !row.error.is_empty() {
                row.error.clone()
            } else if row.total_bytes == 0 {
                "Failed".to_string()
            } else {
                format!("{total} · failed")
            }
        }
        Status::Queued => {
            if row.total_bytes == 0 {
                "Queued".to_string()
            } else {
                format!("{total} · queued")
            }
        }
        Status::Canceled => {
            if row.total_bytes == 0 {
                "Canceled".to_string()
            } else {
                format!("{total} · canceled")
            }
        }
        Status::Unknown(value) => value.clone(),
    }
}

/// Progress is meaningful only while a transfer is in flight. Finished and
/// terminal rows omit the lane entirely instead of leaving a full/empty track.
fn shows_progress(row: &DownloadRow) -> bool {
    matches!(row.status, Status::Active | Status::Paused | Status::Queued)
}

fn progress_lane(row: &DownloadRow, cx: &Context<RootView>) -> impl IntoElement {
    let id = row.id;
    let label = format!("Download progress for {}", row.filename());
    let tint = tokens::status_tint(&row.status, cx);
    let progress = Progress::new(("download-progress", id))
        .xsmall()
        .loading(row.status == Status::Active && row.progress < 0.0)
        .value(row.progress.clamp(0.0, 1.0) * 100.0)
        .color(tint.foreground)
        .accessibility_label(label);

    div()
        .id(("download-progress-lane", id))
        .debug_selector(move || format!("download-progress-{id}"))
        .mt_1()
        .w_full()
        .child(progress)
}

fn status_tag(
    row: &DownloadRow,
    pending: Option<crate::model::TransferControl>,
    cx: &Context<RootView>,
) -> Tag {
    let tint = tokens::status_tint(&row.status, cx);
    let label = match &row.status {
        Status::Active => "Downloading".to_string(),
        Status::Done => "Done".to_string(),
        Status::Paused => "Paused".to_string(),
        Status::Error => "Failed".to_string(),
        Status::Queued => "Queued".to_string(),
        Status::Canceled => "Canceled".to_string(),
        Status::Unknown(value) => value.clone(),
    };
    Tag::custom(tint.background, tint.foreground, tint.border)
        .xsmall()
        .text_xs()
        .px_2()
        .py_0p5()
        .rounded_full()
        .flex_shrink_0()
        .child(pending.map_or(label, |control| control.pending_label().to_string()))
}

fn empty_state(connected: bool, cx: &Context<RootView>) -> impl IntoElement {
    let foreground = cx.theme().foreground;
    let muted_foreground = cx.theme().muted_foreground;
    v_flex()
        .id("download-empty")
        .debug_selector(|| "download-empty".to_string())
        .flex_1()
        .items_center()
        .justify_center()
        .gap_2()
        .p_8()
        .child(
            Icon::new(if connected {
                IconName::Inbox
            } else {
                IconName::CloudOff
            })
            .large()
            .text_color(muted_foreground),
        )
        .child(
            Label::new(if connected {
                "No downloads match the current filters."
            } else {
                "Waiting for the CDM daemon to connect."
            })
            .text_base()
            .text_color(foreground),
        )
        .child(
            Label::new(if connected {
                "Try clearing the search or choosing another category."
            } else {
                "The download list will appear when the daemon is available."
            })
            .text_sm()
            .text_color(muted_foreground),
        )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::MAX_ROWS;
    use gpui_kit::test::TestWindowExt as _;
    use gpui_kit::{Modifiers, ScrollStrategy, TestAppContext};

    fn draw(cx: &mut gpui_kit::VisualTestContext) {
        cx.update(|window, cx| window.render_frame(cx));
    }

    fn click(cx: &mut gpui_kit::VisualTestContext, selector: &'static str) {
        let bounds = cx
            .debug_bounds(selector)
            .unwrap_or_else(|| panic!("{selector} is not rendered"));
        cx.simulate_click(bounds.center(), Modifiers::none());
        draw(cx);
    }

    #[test]
    fn file_category_uses_the_full_extension_before_display_truncation() {
        let row = DownloadRow::new(
            1,
            0,
            "https://example.com/installer.AppImage",
            "/tmp/installer.AppImage",
            Status::Queued,
            0.0,
        );

        assert_eq!(file_extension(&row), "APPI");
        assert_eq!(file_kind(&row), tokens::FileKind::Installer);
    }

    #[test]
    fn active_subtitle_formats_eta_and_omits_unavailable_estimates() {
        let mut row = DownloadRow {
            status: Status::Active,
            bytes_received: 10,
            speed_bps: 2,
            eta_seconds: crate::model::UNKNOWN_ETA,
            ..DownloadRow::default()
        };

        for (total, duration) in [(11, "00:01"), (130, "01:00"), (7212, "01:00:01")] {
            row.total_bytes = total;
            assert!(meta_line(&row).ends_with(&format!(" · {duration} left")));
        }

        row.eta_seconds = 30;
        assert!(meta_line(&row).ends_with(" · 00:30 left"));

        for status in [
            Status::Done,
            Status::Paused,
            Status::Queued,
            Status::Error,
            Status::Canceled,
        ] {
            row.status = status;
            assert!(!meta_line(&row).contains(" left"));
        }

        row.status = Status::Active;
        for (total, speed) in [(100, 0), (0, 2), (10, 2), (9, 2)] {
            row.total_bytes = total;
            row.speed_bps = speed;
            assert!(!meta_line(&row).contains(" left"));
        }
    }

    #[gpui_kit::test]
    fn active_subtitle_fits_on_one_line_at_minimum_width_in_both_themes(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            view.model.downloads.set_rows(vec![DownloadRow {
                bytes_received: 4 * 1024 * 1024,
                total_bytes: 1024 * 1024 * 1024,
                speed_bps: 4 * 1024 * 1024,
                ..DownloadRow::new(1, 0, "", "/tmp/archive.zip", Status::Active, 0.004)
            }]);
            cx.notify();
        });
        cx.simulate_window_resize(
            cx.windows()[0],
            size(
                px(crate::ui::MIN_WINDOW_WIDTH),
                px(crate::ui::MIN_WINDOW_HEIGHT),
            ),
        );

        for theme in [crate::theme::ThemeId::Light, crate::theme::ThemeId::Dark] {
            let subtitle = cx.update(|window, cx| {
                crate::ui::theme_bridge::apply(theme, false, cx);
                window.render_frame(cx);
                let subtitle = window.find(("download-subtitle", 1_u32));
                assert_eq!(
                    subtitle.value(),
                    Some("4.0 MB of 1.0 GB · 4.0 MB/s · 04:15 left")
                );
                assert!(subtitle.bounds().size.height < rems(2.).to_pixels(window.rem_size()));
                subtitle.bounds()
            });
            let status = cx
                .debug_bounds("status-1")
                .expect("status pill is rendered");
            assert!(subtitle.right() <= status.left());
        }
    }

    #[gpui_kit::test]
    fn long_lists_render_only_the_visible_range(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            let rows = (1..=MAX_ROWS as u32)
                .map(|id| {
                    DownloadRow::new(
                        id,
                        0,
                        format!("https://example.com/{id}.zip"),
                        format!("/tmp/{id}.zip"),
                        Status::Done,
                        1.0,
                    )
                })
                .collect();
            view.model.downloads.set_rows(rows);
            cx.notify();
        });
        draw(cx);

        assert!(cx.debug_bounds("download-1").is_some());
        assert!(
            cx.debug_bounds("download-200").is_none(),
            "rows below the viewport must not be built"
        );

        view.update(cx, |view, _| {
            view.list_scroll.scroll_to_item(200, ScrollStrategy::Top);
        });
        draw(cx);
        assert!(cx.debug_bounds("download-201").is_some());
    }

    #[gpui_kit::test]
    fn selection_follows_the_keyboard_and_survives_a_refresh(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        click(cx, "download-1");
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.selected_id()),
            Some(1)
        );

        cx.update(|window, cx| window.press("down", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.selected_id()),
            Some(2)
        );

        cx.update(|window, cx| window.press("end", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.selected_id()),
            Some(10)
        );

        cx.update(|window, cx| window.press("home", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.selected_id()),
            Some(1)
        );

        // A refresh replaces rows by identity, so the selection stays on the
        // same download instead of on a position.
        view.update(cx, |view, cx| {
            let rows = view.model.downloads.rows().to_vec();
            view.model.downloads.apply_snapshot(rows);
            cx.notify();
        });
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.selected_id()),
            Some(1)
        );
    }

    #[gpui_kit::test]
    fn enter_opens_details_for_a_non_completed_row(cx: &mut TestAppContext) {
        use crate::model::Dialog;

        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        click(cx, "download-1");
        cx.update(|window, cx| window.press("down", cx));
        draw(cx);
        cx.update(|window, cx| window.press("enter", cx));
        draw(cx);
        assert!(view.read_with(cx, |view, _| {
            view.model.downloads.dialogs.is_open(Dialog::Details)
        }));
    }

    #[gpui_kit::test]
    fn progress_is_rendered_only_for_in_flight_rows(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            if let Some(row) = view.model.downloads.row_mut(6) {
                row.status = Status::Canceled;
            }
            cx.notify();
        });
        draw(cx);

        for id in [2, 3, 7, 9] {
            assert!(
                cx.debug_bounds(progress_selector(id)).is_some(),
                "active, paused, and queued row {id} keeps its progress lane"
            );
        }
        for id in [1, 4, 5, 6, 8, 10] {
            assert!(
                cx.debug_bounds(progress_selector(id)).is_none(),
                "finished, failed, or canceled row {id} has no progress element"
            );
        }
    }

    #[gpui_kit::test]
    fn live_progress_keeps_the_download_visible_across_refreshes(cx: &mut TestAppContext) {
        use crate::model::{ProgressV2, StatusFilter};

        let (view, cx) = crate::ui::add_root_window(cx);
        let snapshot = view.read_with(cx, |view, _| view.model.downloads.row(2).unwrap().clone());
        view.update(cx, |view, cx| {
            view.model
                .downloads
                .filter
                .set_status(StatusFilter::Downloading);
            cx.notify();
        });

        for (progress, bytes_received) in [(-1.0, 10), (0.25, 25), (0.5, 50)] {
            view.update(cx, |view, cx| {
                view.model.downloads.apply_progress_v2(&ProgressV2 {
                    download_id: snapshot.id,
                    status: "Downloading".into(),
                    progress,
                    bytes_received,
                    total_bytes: if progress < 0.0 { 0 } else { 100 },
                    ..ProgressV2::default()
                });
                cx.notify();
            });
            draw(cx);
            assert!(cx.debug_bounds("download-progress-2").is_some());

            view.update(cx, |view, cx| {
                view.model.downloads.apply_snapshot([snapshot.clone()]);
                assert_eq!(view.model.downloads.row(2).unwrap().progress, progress);
                cx.notify();
            });
            draw(cx);
            assert!(cx.debug_bounds("download-progress-2").is_some());
        }
    }

    #[gpui_kit::test]
    fn status_and_action_lanes_share_the_far_right_spine(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        // Force a long and a short filename into the same visible list so a
        // content-based layout would expose horizontal jitter.
        view.update(cx, |view, cx| {
            let mut rows = view.model.downloads.rows().to_vec();
            rows[0].dest_path = "/downloads/a.zip".to_string();
            rows[1].dest_path =
                "/downloads/a-very-long-name-that-must-truncate-inside-the-middle-column.mp4"
                    .to_string();
            view.model.downloads.set_rows(rows);
            cx.notify();
        });
        draw(cx);

        let status_edges = (1u32..=5)
            .map(|id| {
                cx.debug_bounds(status_selector(id))
                    .unwrap_or_else(|| panic!("status lane for row {id}"))
                    .right()
            })
            .collect::<Vec<_>>();
        let more_edges = (1u32..=5)
            .map(|id| {
                cx.debug_bounds(more_selector(id))
                    .unwrap_or_else(|| panic!("action lane for row {id}"))
                    .right()
            })
            .collect::<Vec<_>>();
        for edges in [&status_edges, &more_edges] {
            let first = edges[0];
            assert!(
                edges.iter().all(|edge| *edge == first),
                "all row lanes must end on one spine: {edges:?}"
            );
        }
        let list = cx
            .debug_bounds("download-list")
            .expect("download list is rendered");
        assert!(
            more_edges.iter().all(|edge| *edge <= list.right() + px(1.)),
            "the action lane must stay inside the list: {more_edges:?} vs {list:?}"
        );
    }

    fn progress_selector(id: u32) -> &'static str {
        match id {
            1 => "download-progress-1",
            2 => "download-progress-2",
            3 => "download-progress-3",
            4 => "download-progress-4",
            5 => "download-progress-5",
            6 => "download-progress-6",
            7 => "download-progress-7",
            8 => "download-progress-8",
            9 => "download-progress-9",
            10 => "download-progress-10",
            _ => panic!("unknown progress selector"),
        }
    }

    fn status_selector(id: u32) -> &'static str {
        match id {
            1 => "status-1",
            2 => "status-2",
            3 => "status-3",
            4 => "status-4",
            5 => "status-5",
            _ => panic!("unknown status selector"),
        }
    }

    fn more_selector(id: u32) -> &'static str {
        match id {
            1 => "more-1",
            2 => "more-2",
            3 => "more-3",
            4 => "more-4",
            5 => "more-5",
            _ => panic!("unknown action selector"),
        }
    }

    #[gpui_kit::test]
    fn empty_and_offline_states_explain_the_next_step(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            view.model.downloads.set_rows(Vec::new());
            view.model.connected = false;
            cx.notify();
        });
        draw(cx);
        assert!(cx.debug_bounds("download-empty").is_some());
        let bounds = cx
            .debug_bounds("download-empty")
            .expect("empty state is rendered");
        assert!(bounds.size.height > px(0.));
    }

    #[gpui_kit::test]
    fn filtering_hides_rows_and_clears_a_selection_that_left_the_view(cx: &mut TestAppContext) {
        use crate::model::Tab;

        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        click(cx, "download-2");
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.selected_id()),
            Some(2)
        );

        view.update(cx, |view, cx| {
            view.model.downloads.filter.set_tab(Tab::Completed);
            view.model.downloads.sync_selection();
            cx.notify();
        });
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.selected_id()),
            None
        );
        assert!(cx.debug_bounds("download-2").is_none());
    }
}
