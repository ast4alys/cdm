//! Connection, aggregate transfer rate and destination capacity.

use super::components::ButtonLabel as _;
use crate::model::{AppModel, Status, StorageVolume};
use gpui_kit::assets::IconName;
use gpui_kit::component::{ActiveTheme as _, button::ButtonVariants as _, popover::Popover};
use gpui_kit::{Anchor, Context, IntoElement, div, prelude::*, px};

use super::RootView;
use super::components::{self, format};
use super::tokens::*;

pub(super) fn status_bar(
    model: &AppModel,
    client_width: f32,
    cx: &Context<RootView>,
) -> impl IntoElement {
    let active = model.active_count();
    let (state, rate) = if !model.connected {
        ("Disconnected".to_owned(), format::UNAVAILABLE.to_owned())
    } else if active == 0 {
        let (count, bytes) =
            model
                .downloads
                .selected_rows()
                .fold((0, 0u64), |(count, bytes), row| {
                    (
                        count + 1,
                        bytes.saturating_add(row.total_bytes.max(row.bytes_received)),
                    )
                });
        if count > 0 {
            (
                format!("{count} selected · {}", format::bytes(bytes)),
                String::new(),
            )
        } else {
            ("Idle".to_owned(), format::rate(0))
        }
    } else {
        let total = model
            .downloads
            .rows()
            .iter()
            .filter(|row| row.status == Status::Active)
            .fold(0u64, |rate, row| rate.saturating_add(row.speed_bps));
        (
            format!("Connected · {active} active"),
            format!("↓ {}", format::rate(total)),
        )
    };
    let path = if model.default_folder.trim().is_empty() {
        crate::model::default_download_folder()
    } else {
        model.default_folder.clone()
    };
    let volume = model
        .storage
        .as_deref()
        .and_then(|volumes| crate::platform::destination_volume(&path, volumes));
    let warning = volume.is_some_and(|volume| {
        let remaining = model
            .downloads
            .rows()
            .iter()
            .filter(|row| {
                matches!(row.status, Status::Active | Status::Queued | Status::Paused)
                    && crate::platform::destination_volume(
                        &row.dest_path,
                        model.storage.as_deref().unwrap_or_default(),
                    )
                    .is_some_and(|destination| destination.mount_point() == volume.mount_point())
            })
            .fold(0u64, |total, row| {
                total.saturating_add(row.total_bytes.saturating_sub(row.bytes_received))
            });
        remaining > volume.usage().available()
    });
    let capacity = volume.map_or_else(
        || "Storage unavailable".to_owned(),
        |volume| format!("{} free", format::bytes(volume.usage().available())),
    );
    let label = if warning {
        format!("{capacity} · Insufficient space")
    } else {
        capacity
    };
    let icon = if warning {
        IconName::TriangleAlert
    } else {
        IconName::HardDrive
    };
    let trigger = if client_width < NARROW_AT {
        components::icon_target("storage-details-trigger", icon, label, true)
    } else {
        components::button("storage-details-trigger")
            .ghost()
            .h(px(INLINE))
            .icon(icon)
            .caption(label.clone())
            .accessibility_label(label)
    };
    let trigger = trigger.when(warning, |trigger| trigger.text_color(cx.theme().warning));
    let volume = volume.cloned();
    let dot = if model.connected {
        cx.theme().success
    } else {
        cx.theme().danger
    };

    div()
        .id("status-bar")
        .debug_selector(|| "status-bar".into())
        .flex()
        .items_center()
        .gap(px(REGION))
        .px(px(INSET))
        .h(px(FOOTER))
        .flex_shrink_0()
        .bg(cx.theme().status_bar)
        .text_color(cx.theme().muted_foreground)
        .child(
            div()
                .size(px(BADGE_RADIUS))
                .rounded_full()
                .bg(dot)
                .flex_shrink_0(),
        )
        .child(Text::Help.style(div()).truncate().child(state))
        .child(Text::Metric.style(div()).truncate().child(rate))
        .child(
            div().ml_auto().flex_shrink_0().child(
                Popover::new("destination-storage")
                    .anchor(Anchor::BottomRight)
                    .trigger(trigger)
                    .content(move |_, _, cx| storage_details(&path, volume.as_ref(), warning, cx)),
            ),
        )
}

fn storage_details(
    path: &str,
    volume: Option<&StorageVolume>,
    warning: bool,
    cx: &gpui_kit::App,
) -> gpui_kit::Stateful<gpui_kit::Div> {
    div()
        .id("storage-details")
        .flex()
        .flex_col()
        .gap(px(GAP))
        .max_w(px(SEARCH_MAX))
        .child(Text::Section.style(div()).child("Destination storage"))
        .child(Text::Body.style(div()).child(path.to_owned()))
        .when(warning, |body| {
            body.child(
                Text::Action
                    .style(div())
                    .text_color(cx.theme().warning)
                    .child("Insufficient space"),
            )
        })
        .when_some(volume, |body, volume| {
            let usage = volume.usage();
            let source = volume.source().to_owned();
            body.child(
                Text::Help
                    .style(div())
                    .child(format!("Mount · {}", volume.mount_point())),
            )
            .child(
                Text::Metric
                    .style(div())
                    .child(format!("Used · {}", format::bytes(usage.used()))),
            )
            .child(
                Text::Metric
                    .style(div())
                    .child(format!("Available · {}", format::bytes(usage.available()))),
            )
            .child(
                Popover::new("volume-identifier")
                    .trigger(components::button("show-volume").ghost().caption("Details"))
                    .content(move |_, _, _| Text::Help.style(div()).child(source.clone())),
            )
        })
        .when(volume.is_none(), |body| body.child("Storage unavailable"))
}
