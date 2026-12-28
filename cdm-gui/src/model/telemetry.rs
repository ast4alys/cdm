//! Coalesce daemon progress for display while applying state changes immediately.

use std::collections::HashMap;
use std::time::{Duration, Instant};

use super::ProgressV2;
use super::{Model, Status};

const DISPLAY_INTERVAL: Duration = Duration::from_secs(1);

#[derive(Default)]
pub(crate) struct Telemetry {
    transfers: HashMap<u32, TransferUpdate>,
}

#[derive(Default)]
struct TransferUpdate {
    displayed_at: Option<Instant>,
    pending: Option<ProgressV2>,
}

impl Telemetry {
    pub(crate) fn clear(&mut self) {
        self.transfers.clear();
    }

    pub(crate) fn remove(&mut self, id: u32) {
        self.transfers.remove(&id);
    }

    pub(crate) fn receive(&mut self, model: &mut Model, event: ProgressV2, now: Instant) -> bool {
        let id = event.download_id;
        let Some(row) = model.row(id) else {
            return false;
        };
        let status = if event.status.is_empty() {
            row.status.clone()
        } else {
            Status::parse(&event.status)
        };
        if status != Status::Active {
            self.remove(id);
        } else if status != row.status || event.error != row.error {
            self.transfers.insert(
                id,
                TransferUpdate {
                    displayed_at: Some(now),
                    pending: None,
                },
            );
        } else {
            self.transfers.entry(id).or_default().pending = Some(event);
            return false;
        }
        model.apply_progress_v2(&event);
        true
    }

    pub(crate) fn flush(&mut self, model: &mut Model, now: Instant) -> bool {
        let mut changed = false;
        for (&id, update) in &mut self.transfers {
            if update
                .displayed_at
                .is_some_and(|at| now.duration_since(at) < DISPLAY_INTERVAL)
            {
                continue;
            }
            if let Some(event) = update.pending.take()
                && model
                    .row(id)
                    .is_some_and(|row| row.status == Status::Active)
            {
                model.apply_progress_v2(&event);
                update.displayed_at = Some(now);
                changed = true;
            }
        }
        changed
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::DownloadRow;

    #[test]
    fn delayed_daemon_progress_keeps_reported_speed_and_eta() {
        let mut model = Model::new();
        model.set_rows(vec![DownloadRow::new(1, 0, "", "", Status::Active, 0.)]);
        let mut telemetry = Telemetry::default();
        let now = Instant::now();
        let progress = ProgressV2 {
            download_id: 1,
            bytes_received: 1_000,
            total_bytes: 8_000,
            speed_bps: 1_200,
            eta_seconds: 17,
            status: "ACTIVE".into(),
            ..ProgressV2::default()
        };
        telemetry.receive(&mut model, progress.clone(), now);
        assert!(telemetry.flush(&mut model, now));
        let delayed = now + Duration::from_secs(4);
        telemetry.receive(&mut model, progress, delayed);
        assert!(telemetry.flush(&mut model, delayed));

        let row = model.row(1).unwrap();
        assert_eq!(row.speed_bps, 1_200);
        assert_eq!(row.active_eta_seconds(), Some(17));
    }

    #[test]
    fn displays_latest_progress_at_the_next_interval_and_applies_pause_immediately() {
        let mut model = Model::new();
        model.set_rows(vec![DownloadRow::new(1, 0, "", "", Status::Active, 0.)]);
        let mut telemetry = Telemetry::default();
        let now = Instant::now();
        let event = |bytes, speed, eta, status: &str| ProgressV2 {
            download_id: 1,
            bytes_received: bytes,
            total_bytes: 8_000,
            speed_bps: speed,
            eta_seconds: eta,
            status: status.into(),
            progress: bytes as f32 / 8_000.,
            ..ProgressV2::default()
        };
        telemetry.receive(&mut model, event(0, 1_000, 8, "ACTIVE"), now);
        assert!(telemetry.flush(&mut model, now));

        let batch = now + Duration::from_millis(500);
        telemetry.receive(&mut model, event(500, 1_100, 7, "ACTIVE"), batch);
        telemetry.receive(&mut model, event(700, 1_200, 6, "ACTIVE"), batch);
        assert!(!telemetry.flush(&mut model, batch));
        assert_eq!(model.row(1).unwrap().speed_bps, 1_000);
        assert_eq!(model.row(1).unwrap().active_eta_seconds(), Some(8));

        let next_display = now + Duration::from_secs(1);
        assert!(telemetry.flush(&mut model, next_display));
        let row = model.row(1).unwrap();
        assert_eq!(row.bytes_received, 700);
        assert_eq!(row.speed_bps, 1_200);
        assert_eq!(row.active_eta_seconds(), Some(6));

        let unknown = super::super::UNKNOWN_ETA;
        let next_batch = now + Duration::from_secs(2);
        telemetry.receive(
            &mut model,
            event(1_000, 1_300, unknown, "ACTIVE"),
            next_batch,
        );
        assert!(telemetry.flush(&mut model, next_batch));
        assert_eq!(model.row(1).unwrap().active_eta_seconds(), None);

        let pause = next_batch + Duration::from_millis(100);
        telemetry.receive(&mut model, event(1_100, 1_400, 5, "ACTIVE"), pause);
        assert!(telemetry.receive(&mut model, event(1_100, 0, unknown, "PAUSED"), pause));
        assert!(!telemetry.flush(&mut model, now + Duration::from_secs(3)));
        assert_eq!(model.row(1).unwrap().status, Status::Paused);
        assert_eq!(model.row(1).unwrap().speed_bps, 0);
    }
}
