//! Sample cumulative byte counters independently of the daemon's event cadence.

use std::collections::{HashMap, VecDeque};
use std::time::{Duration, Instant};

use super::ProgressV2;
use super::{Model, Status, UNKNOWN_ETA};

const WINDOW: Duration = Duration::from_secs(3);
const DISPLAY_INTERVAL: Duration = Duration::from_secs(1);

#[derive(Default)]
pub(crate) struct Telemetry {
    transfers: HashMap<u32, TransferSamples>,
}

#[derive(Default)]
pub(crate) struct TransferSamples {
    samples: VecDeque<(Instant, u64)>,
    displayed_at: Option<Instant>,
}

impl TransferSamples {
    pub(crate) fn record(&mut self, now: Instant, bytes: u64, immediate: bool) -> Option<u64> {
        if self
            .samples
            .back()
            .is_some_and(|&(at, previous)| bytes < previous || now.duration_since(at) > WINDOW)
        {
            self.samples.clear();
        }
        // Multiple IPC events can arrive in the same poll. Keep only the most
        // recent cumulative counter at that instant.
        if let Some((at, previous)) = self.samples.back_mut()
            && *at == now
        {
            *previous = bytes;
        } else {
            self.samples.push_back((now, bytes));
        }
        while self.samples.len() > 1 && now.duration_since(self.samples[1].0) >= WINDOW {
            self.samples.pop_front();
        }
        if !immediate
            && self
                .displayed_at
                .is_some_and(|at| now.duration_since(at) < DISPLAY_INTERVAL)
        {
            return None;
        }
        self.displayed_at = Some(now);
        let (first_at, first_bytes) = self.samples[0];
        let elapsed = now.duration_since(first_at);
        if elapsed.is_zero() {
            return Some(0);
        }
        let mut start = 0.;
        if elapsed > WINDOW {
            let (second_at, second_bytes) = self.samples[1];
            let interval = second_at.duration_since(first_at).as_secs_f64();
            start =
                (second_bytes - first_bytes) as f64 * (elapsed - WINDOW).as_secs_f64() / interval;
        }
        Some(
            (((bytes - first_bytes) as f64 - start) / elapsed.min(WINDOW).as_secs_f64()).round()
                as u64,
        )
    }
}

impl Telemetry {
    pub(crate) fn clear(&mut self) {
        self.transfers.clear();
    }

    pub(crate) fn remove(&mut self, id: u32) {
        self.transfers.remove(&id);
    }

    pub(crate) fn receive(
        &mut self,
        model: &mut Model,
        mut event: ProgressV2,
        now: Instant,
    ) -> bool {
        let id = event.download_id;
        let Some(row) = model.row(id) else {
            return false;
        };
        let status = if event.status.is_empty() {
            row.status.clone()
        } else {
            Status::parse(&event.status)
        };
        let changed_state = status != row.status || event.error != row.error;
        if status != Status::Active {
            self.remove(id);
            event.speed_bps = 0;
            event.eta_seconds = UNKNOWN_ETA;
        } else {
            if row.status != Status::Active {
                self.remove(id);
            }
            let samples = self.transfers.entry(id).or_default();
            let Some(rate) = samples.record(now, event.bytes_received, changed_state) else {
                return false;
            };
            event.speed_bps = rate;
            event.eta_seconds = UNKNOWN_ETA;
        }
        model.apply_progress_v2(&event);
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::DownloadRow;

    #[test]
    fn samples_recent_bytes_and_limits_display_updates_without_delaying_state() {
        let mut model = Model::new();
        model.set_rows(vec![DownloadRow::new(1, 0, "", "", Status::Active, 0.)]);
        let mut telemetry = Telemetry::default();
        let now = Instant::now();
        let event = |bytes, status: &str| ProgressV2 {
            download_id: 1,
            bytes_received: bytes,
            total_bytes: 8_000,
            status: status.into(),
            progress: bytes as f32 / 8_000.,
            ..ProgressV2::default()
        };
        assert!(telemetry.receive(&mut model, event(0, "ACTIVE"), now));
        assert!(!telemetry.receive(
            &mut model,
            event(500, "ACTIVE"),
            now + Duration::from_millis(500)
        ));
        assert!(telemetry.receive(
            &mut model,
            event(1_000, "ACTIVE"),
            now + Duration::from_secs(1)
        ));
        assert_eq!(model.row(1).unwrap().speed_bps, 1_000);
        assert!(telemetry.receive(
            &mut model,
            event(7_000, "ACTIVE"),
            now + Duration::from_secs(4)
        ));
        assert_eq!(model.row(1).unwrap().speed_bps, 2_000);
        assert_eq!(model.row(1).unwrap().active_eta_seconds(), Some(1));
        assert!(telemetry.receive(
            &mut model,
            event(7_000, "PAUSED"),
            now + Duration::from_millis(4_100)
        ));
        assert_eq!(model.row(1).unwrap().status, Status::Paused);
        assert_eq!(model.row(1).unwrap().speed_bps, 0);
    }
}
