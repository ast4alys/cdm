// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "bandwidth.h"
#include "../utils/config.h"
#include "thread.h"

enum { BURST_US = 16000, MAX_WAIT_MS = 8 };

static BandwidthLimiter global_limiter;

/* Only consume credit that has already accrued. A canceled callback leaves
 * no future reservation for another download to wait behind. */
static uint64_t acquire_available(BandwidthLimiter *limiter, uint64_t rate,
                                  uint64_t remaining, uint64_t now) {
  if (!rate)
    return remaining;
  uint64_t burst = rate < 63 ? (1000000 + rate - 1) / rate : BURST_US;
  uint64_t floor = now > burst ? now - burst : 0;
  uint64_t previous = atomic_load(&limiter->next_us), grant, next;
  do {
    uint64_t start = previous > floor ? previous : floor;
    if (start >= now)
      return 0;
    uint64_t interval = now - start;
    uint64_t credit = rate / 1000000 * interval +
                      (rate % 1000000) * interval / 1000000;
    grant = credit < remaining ? credit : remaining;
    if (!grant)
      return 0;
    if (grant > UINT64_MAX / 1000000)
      grant = UINT64_MAX / 1000000;
    uint64_t units = grant * 1000000;
    next = start + units / rate + (units % rate != 0);
  } while (!atomic_compare_exchange_weak(&limiter->next_us, &previous, next));
  return grant;
}

static unsigned wait_ms(uint64_t remaining, uint64_t rate) {
  if (!remaining || !rate)
    return 0;
  long double delay = (long double)remaining * 1000 / rate;
  return delay >= MAX_WAIT_MS ? MAX_WAIT_MS : (unsigned)delay + 1;
}

bool bandwidth_acquire_for_job(BandwidthLimiter *job, const _Atomic uint64_t *cap,
                               const _Atomic uint64_t *soft_cap, uint64_t bytes,
                               const _Atomic bool *cancel, const _Atomic bool *pause,
                               const _Atomic bool *interrupted) {
  if (job)
    atomic_fetch_add(&job->received, bytes);
  uint64_t global_remaining = bytes;
  uint64_t job_remaining = job ? bytes : 0;
  for (;;) {
    if ((cancel && atomic_load(cancel)) || (pause && atomic_load(pause)) ||
        (interrupted && atomic_load(interrupted)))
      return false;
    uint64_t job_cap = cap ? atomic_load(cap) : 0;
    uint64_t rate = soft_cap ? atomic_load(soft_cap) : 0;
    if (!rate || (job_cap && job_cap < rate))
      rate = job_cap;
    uint64_t global_cap = config_get_max_speed_bytes_per_sec();
    if ((!global_remaining || !global_cap) && (!job_remaining || !rate))
      return true;
    uint64_t now = (uint64_t)dm_monotonic_us();
    if (job_remaining && rate) {
      job_remaining -= acquire_available(job, rate, job_remaining, now);
      if (job_remaining) {
        dm_thread_sleep_ms(wait_ms(job_remaining, rate));
        continue;
      }
    }
    /* Let other jobs use the global budget while this job waits for its cap. */
    if (global_remaining && global_cap) {
      global_remaining -= acquire_available(&global_limiter, global_cap, global_remaining, now);
      if (global_remaining && global_cap) {
        dm_thread_sleep_ms(wait_ms(global_remaining, global_cap));
        continue;
      }
    }
    return true;
  }
}

bool bandwidth_acquire(uint64_t bytes, const _Atomic bool *cancel,
                       const _Atomic bool *pause) {
  return bandwidth_acquire_for_job(NULL, NULL, NULL, bytes, cancel, pause, NULL);
}
