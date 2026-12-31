//! Virtualized transfer rows with a shared responsive column grid.

use std::rc::Rc;

use crate::model::{AppModel, DownloadRow, FileTypeFilter, Status, StatusFilter};
use gpui_kit::assets::IconName;
use gpui_kit::component::{
    ActiveTheme as _, Icon, Sizable as _, VirtualListScrollHandle, checkbox::Checkbox,
    menu::DropdownMenu as _, tooltip::Tooltip, v_virtual_list,
};
use gpui_kit::{
    AnyElement, Context, Div, FocusHandle, FontWeight, Pixels, Role, TextRun, WeakEntity, Window,
    div, prelude::*, px, size,
};

use super::commands::{RowCommand, command_spec};
use super::components::{
    self, ButtonLabel as _,
    format::{self, UNAVAILABLE},
};
use super::tokens::{self, *};
use super::{RootView, actions, menu};

#[derive(Clone, Copy, PartialEq, Eq)]
enum Density {
    Wide,
    Medium,
    Compact,
    Stacked,
}

#[derive(Clone, Copy)]
struct Grid {
    width: f32,
    density: Density,
}

impl Grid {
    fn new(width: f32) -> Self {
        let density = if width >= TABLE_WIDE_AT {
            Density::Wide
        } else if width >= COMPACT_AT {
            Density::Medium
        } else if width >= NARROW_AT {
            Density::Compact
        } else {
            Density::Stacked
        };
        Self { width, density }
    }

    fn row_height(self) -> f32 {
        match self.density {
            Density::Wide | Density::Medium => ROW,
            Density::Compact => ROW_COMPACT,
            Density::Stacked => ROW_STACKED,
        }
    }

    fn progress(self) -> f32 {
        if self.density == Density::Wide {
            PROGRESS_WIDE + ((self.width - TABLE_WIDE_AT) * 0.35).min(PROGRESS_WIDE)
        } else {
            PROGRESS_COMPACT
        }
    }

    fn filename_width(self) -> f32 {
        let width = self.width - 2. * INSET - SELECTION_COLUMN - GAP;
        let available = match self.density {
            Density::Wide => (width
                - (self.progress()
                    + ETA_COLUMN
                    + SPEED_COLUMN
                    + SIZE_COLUMN
                    + STATUS_COLUMN
                    + ACTIONS_COLUMN
                    + 7. * GAP))
                .max(FILE_MIN),
            Density::Medium => {
                width
                    - (PROGRESS_COMPACT
                        + ETA_COLUMN
                        + SPEED_COLUMN
                        + STATUS_COLUMN
                        + ACTIONS_COLUMN
                        + 6. * GAP)
            }
            Density::Compact => {
                width - (PROGRESS_COMPACT + STATUS_COLUMN + ACTIONS_COLUMN + 4. * GAP)
            }
            Density::Stacked => width - INLINE - GAP,
        };
        (available - ICON_FILE - GAP).max(0.)
    }

    fn has_telemetry_columns(self) -> bool {
        matches!(self.density, Density::Wide | Density::Medium)
    }

    fn line(self) -> Div {
        div()
            .flex()
            .items_center()
            .w_full()
            .px(px(INSET))
            .gap(px(GAP))
            .min_w_0()
    }

    fn header(self, checkbox: Checkbox, cx: &gpui_kit::App) -> Div {
        self.line()
            .h(px(HEADER))
            .flex_shrink_0()
            .border_b(px(STROKE))
            .border_color(cx.theme().border)
            .text_color(cx.theme().muted_foreground)
            .child(cell(SELECTION_COLUMN).child(checkbox))
            .child(Text::Column.style(div()).flex_1().min_w_0().child("File"))
            .when(self.density != Density::Stacked, |header| {
                header
                    .child(Text::Column.style(cell(self.progress())).child("Progress"))
                    .when(self.has_telemetry_columns(), |header| {
                        header
                            .child(
                                Text::Column
                                    .style(cell(ETA_COLUMN))
                                    .text_right()
                                    .child("ETA"),
                            )
                            .child(
                                Text::Column
                                    .style(cell(SPEED_COLUMN))
                                    .text_right()
                                    .child("Speed"),
                            )
                    })
                    .when(self.density == Density::Wide, |header| {
                        header.child(
                            Text::Column
                                .style(cell(SIZE_COLUMN))
                                .text_right()
                                .child("Size"),
                        )
                    })
                    .child(
                        Text::Column
                            .style(cell(STATUS_COLUMN))
                            .ml(px(GAP))
                            .child("Status"),
                    )
                    .child(cell(ACTIONS_COLUMN))
            })
    }
}

fn cell(width: f32) -> Div {
    div().w(px(width)).flex_shrink_0().min_w_0()
}

pub(super) fn row_height(width: f32) -> f32 {
    Grid::new(width).row_height()
}

pub(super) fn download_list(
    model: &AppModel,
    focus: &FocusHandle,
    scroll: &VirtualListScrollHandle,
    main_width: f32,
    drag_over: bool,
    cx: &mut Context<RootView>,
) -> impl IntoElement {
    let grid = Grid::new(main_width);
    let ids: Rc<Vec<_>> = Rc::new(
        model
            .visible_downloads()
            .into_iter()
            .map(|row| row.id)
            .collect(),
    );
    let empty = ids.is_empty();
    let selected = model.downloads.selected_rows().count();
    let all_selected = selected != 0 && selected == ids.len();
    let checkbox = Checkbox::new("select-visible")
        .small()
        .accessibility_label("Select all visible downloads")
        .checked(all_selected)
        .indeterminate(selected != 0 && !all_selected)
        .on_change(cx.listener(move |this, _, window, cx| {
            if all_selected {
                this.clear_selection();
                this.list_focus.focus(window, cx);
                cx.notify();
            } else {
                this.select_visible(window, cx);
            }
        }));
    let view = cx.entity().downgrade();
    let item_sizes = Rc::new(vec![size(px(0.), px(grid.row_height())); ids.len()]);
    let ring = cx.theme().ring;
    let list = v_virtual_list(
        cx.entity(),
        "download-list-items",
        item_sizes,
        move |this, range, window, cx| {
            range
                .filter_map(|index| {
                    let id = *ids.get(index)?;
                    let row = this.model.downloads.row(id)?;
                    Some(row_view(
                        row,
                        this.pending_control(id),
                        this.is_row_selected(id),
                        this.focused_row_id() == Some(id),
                        grid,
                        this.hovered_row == Some(id),
                        &view,
                        &this.row_menu_focus,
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
        .debug_selector(|| "download-list".into())
        .relative()
        .flex()
        .flex_col()
        .flex_1()
        .min_h_0()
        .bg(cx.theme().table)
        .track_focus(focus)
        .tab_stop(true)
        .key_context(actions::LIST_CONTEXT)
        .role(Role::List)
        .focus_visible(move |style| {
            style.shadow(vec![gpui_kit::BoxShadow {
                color: ring,
                offset: gpui_kit::point(px(0.), px(0.)),
                blur_radius: px(0.),
                spread_radius: px(FOCUS_STROKE),
                inset: true,
            }])
        })
        .on_action(
            cx.listener(|this, _: &actions::ListNext, window, cx| this.step_list(1, window, cx)),
        )
        .on_action(
            cx.listener(|this, _: &actions::ListPrev, window, cx| this.step_list(-1, window, cx)),
        )
        .on_action(
            cx.listener(|this, _: &actions::ExtendListNext, window, cx| {
                this.extend_list(1, window, cx)
            }),
        )
        .on_action(
            cx.listener(|this, _: &actions::ExtendListPrev, window, cx| {
                this.extend_list(-1, window, cx)
            }),
        )
        .on_action(cx.listener(|this, _: &actions::ListFirst, window, cx| {
            this.select_list_index(0, window, cx)
        }))
        .on_action(cx.listener(|this, _: &actions::ListLast, window, cx| {
            this.select_list_index(usize::MAX, window, cx)
        }))
        .on_action(cx.listener(|this, _: &actions::ListActivate, window, cx| {
            this.activate_focused_row(window, cx)
        }))
        .on_action(
            cx.listener(|this, _: &actions::ToggleSelection, window, cx| {
                this.toggle_row_selection(window, cx)
            }),
        )
        .on_action(cx.listener(|this, _: &actions::SelectVisible, window, cx| {
            this.select_visible(window, cx)
        }))
        .on_action(cx.listener(|this, _: &actions::RowActions, window, cx| {
            this.open_focused_row_menu(window, cx)
        }))
        .on_drag_move(
            cx.listener(|this, event: &gpui_kit::DragMoveEvent<String>, _, cx| {
                let hovered = event.bounds.contains(&event.event.position)
                    && crate::model::is_http_url(event.drag(cx).trim());
                if hovered != this.url_drag_over {
                    this.url_drag_over = hovered;
                    cx.notify();
                }
            }),
        )
        .on_drop(cx.listener(|this, url: &String, window, cx| {
            this.url_drag_over = false;
            if crate::model::is_http_url(url.trim()) {
                this.open_add_download_from_url(url, window, cx);
            }
            cx.notify();
        }))
        .when(empty, |element| element.child(empty_state(model, cx)))
        .when(!empty, |element| {
            element
                .child(grid.header(checkbox, cx))
                .child(div().flex_1().min_h_0().child(list))
        })
        .when(drag_over, |list| {
            list.child(
                div()
                    .absolute()
                    .inset_0()
                    .border(px(FOCUS_STROKE))
                    .border_color(ring)
                    .flex()
                    .items_center()
                    .justify_center()
                    .child(
                        Text::Section
                            .style(div())
                            .px(px(INSET))
                            .py(px(GAP))
                            .bg(cx.theme().table)
                            .rounded(px(CONTROL_RADIUS))
                            .child("Drop URL to add a download"),
                    ),
            )
        })
}

#[allow(clippy::too_many_arguments)]
fn row_view(
    row: &DownloadRow,
    pending: Option<crate::model::TransferControl>,
    selected: bool,
    focused: bool,
    grid: Grid,
    hovered: bool,
    view: &WeakEntity<RootView>,
    menu_focus: &FocusHandle,
    window: &mut Window,
    cx: &mut Context<RootView>,
) -> AnyElement {
    let id = row.id;
    let theme = cx.theme();
    let hover = theme.table_hover;
    let selection = theme.selection;
    let accent = theme.primary;
    let foreground = theme.foreground;
    let failure = theme.danger;
    let muted = theme.muted_foreground;
    let success = theme.success;
    let group = format!("transfer-{id}");
    let hover_intensity = components::motion_fraction(
        gpui_kit::ElementId::from(("row-hover", id)),
        hovered,
        HOVER_DURATION,
        window,
        cx,
    );
    let name = file_cell(row, grid.filename_width(), window, cx);
    let percent = percentage(row);
    let speed = if row.status == Status::Active {
        format::rate(row.speed_bps)
    } else {
        String::new()
    };
    let eta = row
        .active_eta_seconds()
        .map_or_else(String::new, format::eta);
    let size = if row.total_bytes > 0 {
        format::bytes(row.total_bytes)
    } else {
        UNAVAILABLE.into()
    };
    let reason = match row.status {
        Status::Error | Status::Expired if !row.error.is_empty() => Some(row.error.clone()),
        Status::Expired => Some("Address expired · Refresh download address".into()),
        _ => None,
    };
    let details = if row.status == Status::Active {
        format!("{speed} · {eta}")
    } else if row.total_bytes != 0 {
        size.clone()
    } else if row.bytes_received != 0 {
        format::bytes(row.bytes_received)
    } else {
        UNAVAILABLE.into()
    };
    let badge = div()
        .id(("status-pill", id))
        .debug_selector(move || format!("status-{id}"))
        .child(components::status_badge(row, pending, cx));
    let progress_color = match row.status {
        Status::Active => accent,
        Status::Done => success,
        _ => muted,
    };
    let progress = components::progress_track(
        ("progress-track", id),
        format!("Download progress for {}", row.filename()),
        percent,
        progress_color,
        cx,
    )
    .debug_selector(move || format!("download-progress-{id}"));
    let percentage = Text::Metric
        .style(div())
        .text_right()
        .text_color(muted)
        .child(percent.map_or_else(
            || {
                if row.bytes_received > 0 {
                    format::bytes(row.bytes_received)
                } else {
                    UNAVAILABLE.into()
                }
            },
            |p| format!("{p:.0}%"),
        ));
    let progress_cell = cell(grid.progress())
        .flex()
        .flex_col()
        .gap_2()
        .child(percentage)
        .child(progress);
    let stacked = grid.density == Density::Stacked;
    let actions = row_actions(
        row,
        pending,
        stacked,
        selected || focused,
        group.clone(),
        view,
        window,
        cx,
    );

    let checkbox = cell(SELECTION_COLUMN).child(
        Checkbox::new(("select-download", id))
            .small()
            .accessibility_label(format!("Select {}", row.filename()))
            .checked(selected)
            .on_change(cx.listener(move |this, _, window, cx| {
                cx.stop_propagation();
                if window.modifiers().shift {
                    this.extend_selection_to(id, window, cx);
                } else {
                    this.toggle_selection_at(id, window, cx);
                }
            })),
    );
    let content = if stacked {
        div()
            .flex()
            .flex_col()
            .justify_center()
            .h_full()
            .child(grid.line().child(checkbox).child(name).child(actions))
            .child(
                grid.line()
                    .child(
                        div()
                            .flex()
                            .flex_col()
                            .flex_1()
                            .min_w_0()
                            .child(badge)
                            .child(
                                Text::Metric
                                    .style(div())
                                    .truncate()
                                    .text_color(if reason.is_some() { failure } else { muted })
                                    .child(reason.unwrap_or(details)),
                            ),
                    )
                    .child(progress_cell),
            )
    } else {
        let file = div()
            .flex_1()
            .min_w_0()
            .flex()
            .flex_col()
            .child(name)
            .when_some(reason, |file, reason| {
                file.child(
                    Text::Help
                        .style(div())
                        .pl(px(ICON_FILE + GAP))
                        .text_color(failure)
                        .truncate()
                        .child(reason),
                )
            })
            .when(
                grid.density == Density::Compact
                    && !matches!(row.status, Status::Error | Status::Expired),
                |file| {
                    file.child(
                        Text::Metric
                            .style(div())
                            .pl(px(ICON_FILE + GAP))
                            .text_color(muted)
                            .truncate()
                            .child(details),
                    )
                },
            );
        grid.line()
            .h_full()
            .child(checkbox)
            .child(file)
            .child(progress_cell)
            .when(grid.has_telemetry_columns(), |line| {
                line.child(metric_cell(ETA_COLUMN, eta, muted))
                    .child(metric_cell(SPEED_COLUMN, speed, muted))
            })
            .when(grid.density == Density::Wide, |line| {
                line.child(metric_cell(SIZE_COLUMN, size, muted))
            })
            .child(cell(STATUS_COLUMN).ml(px(GAP)).child(badge))
            .child(actions)
    };
    let row_element = div()
        .id(("download-row", id))
        .debug_selector(move || format!("download-{id}"))
        .group(group)
        .relative()
        .w_full()
        .h(px(grid.row_height()))
        .overflow_hidden()
        .when(focused, |element| element.track_focus(menu_focus))
        .role(Role::ListItem)
        .aria_selected(selected)
        .aria_label(row.filename().to_string())
        .text_color(foreground)
        .bg(hover.opacity(hover_intensity))
        .on_hover(cx.listener(move |this, hovered, _, cx| {
            let previous = this.hovered_row;
            if *hovered {
                this.hovered_row = Some(id);
            } else if previous == Some(id) {
                this.hovered_row = None;
            }
            if previous != this.hovered_row {
                cx.notify();
            }
        }))
        .when(selected, |element| element.bg(selection))
        .when(
            focused && menu_focus.contains_focused(window, cx)
                || focused && window.last_input_was_keyboard(),
            |element| {
                element.child(
                    div()
                        .absolute()
                        .inset_0()
                        .border(px(FOCUS_STROKE))
                        .border_color(accent),
                )
            },
        )
        .on_click(
            cx.listener(move |this, event: &gpui_kit::ClickEvent, window, cx| {
                this.focus_row(id, window, cx);
                if event.click_count() == 2 && !event.modifiers().modified() {
                    this.activate_focused_row(window, cx);
                }
            }),
        )
        .child(content);
    menu::attach_row_menu(row_element, view.clone(), id).into_any_element()
}

pub(super) fn percentage(row: &DownloadRow) -> Option<f32> {
    if row.status == Status::Done {
        Some(100.)
    } else if row.total_bytes > 0 && row.progress.is_finite() && row.progress >= 0. {
        Some(row.progress.clamp(0., 1.) * 100.)
    } else if row.total_bytes == 0 && row.status == Status::Active {
        crate::model::estimated_progress_fraction(
            row.bytes_received,
            row.progress,
            0,
            row.speed_bps,
            row.eta_seconds,
        )
        .map(|fraction| fraction * 100.)
    } else {
        None
    }
}

fn metric_cell(width: f32, value: String, color: gpui_kit::Hsla) -> Div {
    Text::Metric
        .style(cell(width))
        .text_right()
        .truncate()
        .text_color(color)
        .child(value)
}

fn file_kind(row: &DownloadRow) -> tokens::FileKind {
    let extension = row
        .filename()
        .rsplit_once('.')
        .map_or("", |(_, extension)| extension);
    tokens::FileKind::from_extension(extension)
}

fn file_cell(row: &DownloadRow, width: f32, window: &Window, cx: &gpui_kit::App) -> Div {
    let name = row.filename().replace(['\n', '\r'], " ");
    let icon = match file_kind(row) {
        tokens::FileKind::Media => IconName::Video,
        tokens::FileKind::Archive | tokens::FileKind::Installer => IconName::Folder,
        tokens::FileKind::Document => IconName::FileText,
        tokens::FileKind::Other => IconName::File,
    };
    let color = cx.theme().foreground;
    let measure = |label: &str| {
        let mut font = gpui_kit::font(FONT_FAMILY);
        font.weight = FontWeight::MEDIUM;
        window
            .text_system()
            .shape_line(
                label.to_owned().into(),
                px(BODY_SIZE),
                &[TextRun {
                    len: label.len(),
                    font,
                    color,
                    background_color: None,
                    underline: None,
                    strikethrough: None,
                }],
                None,
            )
            .width
    };
    let visible = middle_ellipsize(&name, px(width), measure);
    div()
        .flex_1()
        .min_w_0()
        .flex()
        .items_center()
        .gap(px(GAP))
        .child(
            Icon::new(icon)
                .size(px(ICON_FILE))
                .flex_shrink_0()
                .text_color(cx.theme().muted_foreground),
        )
        .child(
            Text::Action
                .style(div())
                .id(("filename", row.id))
                .min_w_0()
                .truncate()
                .aria_label(name.clone())
                .tooltip(move |window, cx| Tooltip::new(name.clone()).build(window, cx))
                .child(visible),
        )
}

fn middle_ellipsize(name: &str, width: Pixels, measure: impl Fn(&str) -> Pixels) -> String {
    if measure(name) <= width {
        return name.to_owned();
    }
    let chars: Vec<_> = name
        .char_indices()
        .map(|(index, _)| index)
        .chain(std::iter::once(name.len()))
        .collect();
    let stem_end = name
        .rfind('.')
        .filter(|&position| position > 0)
        .and_then(|position| chars.binary_search(&position).ok())
        .unwrap_or(chars.len() - 1);
    let tail = &name[chars[stem_end]..];
    let tail = if measure(&format!("…{tail}")) <= width {
        tail
    } else {
        ""
    };
    let mut low = 0;
    let mut high = stem_end;
    let candidate = |count: usize| {
        let prefix = count.div_ceil(2);
        let suffix = stem_end - count / 2;
        format!(
            "{}…{}{tail}",
            &name[..chars[prefix]],
            &name[chars[suffix]..chars[stem_end]]
        )
    };
    while low < high {
        let mid = (low + high).div_ceil(2);
        if measure(&candidate(mid)) <= width {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    candidate(low)
}

#[allow(clippy::too_many_arguments)]
fn row_actions(
    row: &DownloadRow,
    pending: Option<crate::model::TransferControl>,
    stacked: bool,
    shown: bool,
    group: String,
    view: &WeakEntity<RootView>,
    window: &mut Window,
    cx: &mut Context<RootView>,
) -> impl IntoElement + use<> {
    use gpui_kit::component::Disableable as _;
    let id = row.id;
    let trigger_focus = window
        .use_keyed_state(("more-focus", id), cx, |_, cx| cx.focus_handle())
        .read(cx)
        .clone();
    let menu_focus = trigger_focus.clone();
    let focused = trigger_focus.is_focused(window);
    let menu_view = view.clone();
    let primary = match row.status {
        Status::Active => Some(RowCommand::Pause),
        Status::Paused => Some(RowCommand::Resume),
        Status::Done => Some(RowCommand::OpenFolder),
        Status::Error | Status::Expired => Some(RowCommand::RefreshUrl),
        _ => None,
    }
    .and_then(|command| command_spec(row, command));
    let width = if stacked { INLINE } else { ACTIONS_COLUMN };
    cell(width)
        .flex()
        .items_center()
        .justify_end()
        .gap(px(LABEL_GAP))
        .when(!shown && !stacked && !focused, |lane| {
            lane.opacity(0.).group_hover(group, |lane| lane.opacity(1.))
        })
        .when_some(primary.filter(|_| !stacked), |lane, spec| {
            let label = spec.label;
            lane.child(
                components::icon_target(("primary-row-action", id), spec.icon, label, true)
                    .accessibility_label(format!("{label}: {}", row.filename()))
                    .disabled(!spec.enabled || pending.is_some())
                    .on_click(cx.listener(move |this, _, window, cx| {
                        cx.stop_propagation();
                        this.run_row_command(id, spec.command, window, cx);
                    })),
            )
        })
        .child(
            div()
                .id(("more-slot", id))
                .debug_selector(move || format!("more-{id}"))
                .child(
                    components::icon_target(
                        ("more", id),
                        IconName::Ellipsis,
                        format!("Actions for {}", row.filename()),
                        true,
                    )
                    .track_focus(&trigger_focus)
                    .dropdown_menu(move |menu, window, cx| {
                        menu::build_row_menu(menu_view.clone(), id, menu, window, cx)
                            .action_context(menu_focus.clone())
                    }),
                ),
        )
}

fn empty_state(model: &AppModel, cx: &mut Context<RootView>) -> impl IntoElement {
    let filter = &model.downloads.filter;
    let search = filter.search();
    let kind = filter.file_type();
    let status = filter.status();
    let no_downloads = model.total_count() == 0;
    let constrained = !search.is_empty() || kind != FileTypeFilter::AllTypes;
    let (icon, heading, detail) = if no_downloads {
        (
            IconName::Inbox,
            "No downloads yet".to_owned(),
            "Add a URL to start your first download.".to_owned(),
        )
    } else if constrained {
        let detail = match (search.is_empty(), kind == FileTypeFilter::AllTypes) {
            (false, true) => format!("No downloads match “{search}”."),
            (true, _) => format!("No downloads match {}.", kind.label()),
            _ => format!("No downloads match “{search}” in {}.", kind.label()),
        };
        (IconName::Search, "No matches".to_owned(), detail)
    } else {
        let state = match filter.tab() {
            crate::model::Tab::Completed => StatusFilter::Completed,
            crate::model::Tab::Downloading => StatusFilter::Downloading,
            _ => status,
        };
        (
            IconName::Inbox,
            format!("No {} downloads", state.label().to_lowercase()),
            String::new(),
        )
    };
    div()
        .id("download-empty")
        .debug_selector(|| "download-empty".into())
        .flex_1()
        .flex()
        .flex_col()
        .items_center()
        .justify_center()
        .gap(px(GAP))
        .px(px(CONTROL))
        .child(
            Icon::new(icon)
                .size(px(ICON_EMPTY))
                .text_color(cx.theme().muted_foreground),
        )
        .child(Text::Section.style(div()).text_center().child(heading))
        .when(!detail.is_empty(), |body| {
            body.child(
                Text::Help
                    .style(div())
                    .max_w(px(MIN_CLIENT))
                    .text_center()
                    .text_color(cx.theme().muted_foreground)
                    .child(detail),
            )
        })
        .when(!no_downloads, |body| {
            body.child(
                components::button("clear-empty")
                    .outline()
                    .caption(if constrained {
                        if kind == FileTypeFilter::AllTypes {
                            "Clear search"
                        } else {
                            "Clear search and file type"
                        }
                    } else {
                        "View all downloads"
                    })
                    .on_click(cx.listener(move |this, _, window, cx| {
                        if constrained {
                            this.clear_queue_query(window, cx);
                        } else {
                            this.set_status_filter(StatusFilter::All, cx);
                        }
                    })),
            )
        })
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui_kit::test::{TestQueryExt as _, TestWindowExt as _};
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

        assert_eq!(file_kind(&row), tokens::FileKind::Installer);
    }

    #[test]
    fn middle_ellipsis_preserves_tail_and_extension_and_respects_width() {
        let measure = |value: &str| px(value.chars().count() as f32);
        assert_eq!(middle_ellipsize("abc.zip", px(10.), measure), "abc.zip");
        assert_eq!(
            middle_ellipsize("αβγδεζηθ.zip", px(9.), measure),
            "αβ…ηθ.zip"
        );
    }

    #[test]
    fn grid_breakpoints_keep_file_and_action_lanes_within_the_view() {
        for (width, height) in [
            (1120., ROW),
            (900., ROW),
            (899., ROW),
            (720., ROW),
            (719., ROW_COMPACT),
            (520., ROW_COMPACT),
            (519., ROW_STACKED),
            (320., ROW_STACKED),
        ] {
            let grid = Grid::new(width);
            assert_eq!(grid.row_height(), height);
            assert!(grid.filename_width() > 0.);
        }
        assert_eq!(440. / Grid::new(900.).row_height(), 10.);
    }

    #[gpui_kit::test]
    fn long_lists_render_only_the_visible_range(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            let rows = (1..=1100)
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
            view.list_scroll.scroll_to_item(1000, ScrollStrategy::Top);
        });
        draw(cx);
        assert!(cx.debug_bounds("download-1001").is_some());
    }

    #[gpui_kit::test]
    fn row_checkboxes_and_select_all_update_the_selection(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        click(cx, "download-1");
        assert!(view.read_with(cx, |view, _| view.selected_ids().is_empty()));

        cx.update(|window, cx| window.click(("select-download", 1u32), cx));
        click(cx, "download-2");
        click(cx, "download-1");
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);

        cx.update(|window, cx| window.click(("select-download", 2u32), cx));
        assert_eq!(
            view.read_with(cx, |view, _| view.selected_ids()),
            vec![1, 2]
        );
        cx.update(|window, cx| window.click(("select-download", 2u32), cx));
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);

        cx.update(|window, cx| {
            assert_eq!(window.find("select-visible").indeterminate(), Some(true));
            window.click("select-visible", cx);
            assert_eq!(window.find("select-visible").checked(), Some(true));
        });
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids().len()), 10);
        cx.update(|window, cx| {
            window.click("select-visible", cx);
            assert_eq!(window.find("select-visible").checked(), Some(false));
            assert_eq!(window.find("select-visible").indeterminate(), Some(false));
        });
        assert!(view.read_with(cx, |view, _| view.selected_ids().is_empty()));
        cx.update(|window, cx| window.click("select-visible", cx));
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids().len()), 10);

        cx.simulate_keystrokes("escape");
        draw(cx);
        assert!(view.read_with(cx, |view, _| view.selected_ids().is_empty()));
        let shortcut = if cfg!(target_os = "macos") {
            "cmd-a"
        } else {
            "ctrl-a"
        };
        cx.simulate_keystrokes(shortcut);
        draw(cx);
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids().len()), 10);
    }

    #[gpui_kit::test]
    fn focus_and_selection_survive_a_refresh(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);

        click(cx, "download-1");
        assert_eq!(view.read_with(cx, |view, _| view.focused_row_id()), Some(1));

        cx.update(|window, cx| window.press("down", cx));
        draw(cx);
        assert_eq!(view.read_with(cx, |view, _| view.focused_row_id()), Some(2));

        cx.update(|window, cx| window.press("end", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.focused_row_id()),
            Some(10)
        );

        cx.update(|window, cx| window.press("home", cx));
        draw(cx);
        assert_eq!(view.read_with(cx, |view, _| view.focused_row_id()), Some(1));

        cx.update(|window, cx| window.press("space", cx));
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);

        // A refresh replaces rows by identity, so the selection stays on the
        // same download instead of on a position.
        view.update(cx, |view, cx| {
            let rows = view.model.downloads.rows().to_vec();
            view.model.downloads.apply_snapshot(rows);
            cx.notify();
        });
        draw(cx);
        assert_eq!(view.read_with(cx, |view, _| view.focused_row_id()), Some(1));
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);
    }

    #[gpui_kit::test]
    fn range_selection_toggle_and_keyboard_menu_use_the_focused_transfer(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        cx.update(|window, cx| {
            window.click(("select-download", 1u32), cx);
            window.click_with_modifiers(("select-download", 2u32), Modifiers::shift(), cx);
        });
        assert_eq!(
            view.read_with(cx, |view, _| view.selected_ids()),
            vec![1, 2]
        );
        cx.update(|window, cx| window.press("shift-down", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.selected_ids()),
            vec![1, 2, 3]
        );
        cx.update(|window, cx| window.press("shift-up", cx));
        draw(cx);
        assert_eq!(
            view.read_with(cx, |view, _| view.selected_ids()),
            vec![1, 2]
        );
        cx.update(|window, cx| window.press("space", cx));
        draw(cx);
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);
        cx.update(|window, cx| window.press("shift-f10", cx));
        draw(cx);
        cx.update(|window, _| {
            assert!(window.try_find_by_label("Copy URL").is_some());
        });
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
    fn double_click_opens_the_clicked_row_without_changing_selection(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        draw(cx);
        cx.update(|window, cx| {
            window.click(("select-download", 1u32), cx);
            window
                .within(("download-row", 2u32))
                .double_click("progress-value", cx);
        });
        assert_eq!(view.read_with(cx, |view, _| view.selected_ids()), vec![1]);
        assert_eq!(
            view.read_with(cx, |view, _| view.model.downloads.dialogs.details_id),
            Some(2)
        );
    }

    #[test]
    fn active_streams_use_reported_progress_then_eta() {
        use crate::ipc::browser::BrowserMediaKind;
        use crate::offer::OfferModel;

        let mut row = DownloadRow {
            status: Status::Active,
            bytes_received: 300,
            speed_bps: 10,
            eta_seconds: 10,
            ..Default::default()
        };
        for kind in [
            BrowserMediaKind::Video,
            BrowserMediaKind::Hls,
            BrowserMediaKind::Dash,
            BrowserMediaKind::None,
        ] {
            let mut offer = OfferModel::new(Default::default(), kind, None, String::new());
            for (reported, expected) in [(0.4, 40.), (-1., 75.), (1., 99.)] {
                row.progress = reported;
                offer.rich_progress = Some(crate::ipc::EventProgressV2 {
                    bytes_received: row.bytes_received,
                    speed_bps: row.speed_bps,
                    eta_seconds: row.eta_seconds,
                    progress: reported,
                    status: "ACTIVE".into(),
                    ..Default::default()
                });
                assert_eq!(percentage(&row), Some(expected));
                assert_eq!(
                    percentage(&row),
                    offer.progress_fraction().map(|fraction| fraction * 100.)
                );
            }
        }
    }

    #[gpui_kit::test]
    fn progress_tracks_keep_their_place_for_all_transfer_states(cx: &mut TestAppContext) {
        let (view, cx) = crate::ui::add_root_window(cx);
        view.update(cx, |view, cx| {
            let row = view.model.downloads.row_mut(6).unwrap();
            row.status = Status::Canceled;
            row.total_bytes = 0;
            cx.notify();
        });
        draw(cx);

        for id in 1..=10 {
            assert!(
                cx.debug_bounds(progress_selector(id)).is_some(),
                "missing progress for {id}"
            );
        }
        view.read_with(cx, |view, _| {
            assert_eq!(percentage(view.model.downloads.row(1).unwrap()), Some(100.));
            assert_eq!(percentage(view.model.downloads.row(6).unwrap()), None);
        });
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
        cx.update(|window, cx| window.click(("select-download", 2u32), cx));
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
