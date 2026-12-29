//! Transfer status and progress semantics.

use crate::model::Status;
use crate::ui::tokens::*;
use gpui_kit::assets::IconName;
use gpui_kit::component::{ActiveTheme as _, Icon};
use gpui_kit::{App, Div, ElementId, Hsla, SharedString, Stateful, div, prelude::*, px};

pub(in crate::ui) fn status_badge(
    row: &crate::model::DownloadRow,
    pending: Option<crate::model::TransferControl>,
    cx: &App,
) -> Div {
    let (label, color) = match &row.status {
        Status::Active => ("Downloading", cx.theme().primary),
        Status::Queued => ("Queued", cx.theme().muted_foreground),
        Status::Paused => ("Paused", cx.theme().warning),
        Status::Done => ("Completed", cx.theme().success),
        Status::Expired => ("Address expired", cx.theme().warning),
        Status::Error => ("Failed", cx.theme().danger),
        Status::Canceled => ("Canceled", cx.theme().muted_foreground),
        Status::Unknown(label) => (label.as_str(), cx.theme().muted_foreground),
    };
    Text::Column
        .style(div())
        .h(px(BADGE_HEIGHT))
        .px(px(LABEL_GAP))
        .gap(px(LABEL_GAP))
        .flex()
        .items_center()
        .rounded(px(BADGE_RADIUS))
        .text_color(color)
        .child(
            Icon::new(status_icon(&row.status))
                .size(px(ICON_SMALL))
                .flex_shrink_0(),
        )
        .child(
            div().truncate().child(
                pending
                    .map_or(label, |control| control.pending_label())
                    .to_owned(),
            ),
        )
}

pub(in crate::ui) fn progress_track(
    id: impl Into<ElementId>,
    label: impl Into<SharedString>,
    value: Option<f32>,
    fill: Hsla,
    cx: &App,
) -> Stateful<Div> {
    use gpui_kit::base::{Progress, ProgressIndicator, ProgressTrack};

    div()
        .id(id)
        .w_full()
        .h(px(TRACK))
        .rounded(px(TRACK_RADIUS))
        .bg(cx.theme().input)
        .when_some(value, |track, value| {
            track.child(
                Progress::new("progress-value")
                    .value(value)
                    .accessibility_label(label)
                    .w_full()
                    .h_full()
                    .child(
                        ProgressTrack::new().w_full().h_full().child(
                            ProgressIndicator::new()
                                .h_full()
                                .w(gpui_kit::relative(value / 100.))
                                .rounded(px(TRACK_RADIUS))
                                .bg(fill),
                        ),
                    ),
            )
        })
}

pub(in crate::ui) fn status_icon(status: &Status) -> IconName {
    match status {
        Status::Active => IconName::Download,
        Status::Queued => IconName::Clock,
        Status::Paused => IconName::Pause,
        Status::Done => IconName::CircleCheck,
        Status::Expired => IconName::RefreshCw,
        Status::Error => IconName::CircleAlert,
        Status::Canceled | Status::Unknown(_) => IconName::CircleX,
    }
}
