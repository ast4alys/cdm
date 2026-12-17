// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_BANDWIDTH_H
#define PLATFORM_BANDWIDTH_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  _Atomic uint64_t next_us;
} BandwidthLimiter;

/* Pace useful bytes against the current global cap and optional job cap.
 * The job limiter is shared by all its workers and starts zero-initialized.
 * An optional soft cap can change or become unlimited while a worker waits. */
bool bandwidth_acquire_for_job(BandwidthLimiter *job, uint64_t job_cap,
                               const _Atomic uint64_t *soft_cap, uint64_t bytes,
                               const _Atomic bool *cancel, const _Atomic bool *pause,
                               const _Atomic bool *interrupted);
bool bandwidth_acquire(uint64_t bytes, const _Atomic bool *cancel,
                       const _Atomic bool *pause);

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_BANDWIDTH_H */
