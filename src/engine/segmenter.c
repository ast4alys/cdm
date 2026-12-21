// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "segmenter.h"

#include <stddef.h>
#include <stdint.h>

int segmenter_plan(uint64_t total_size, int n_workers, Range *out) {
  if (total_size == 0 || n_workers <= 0)
    return 0;

  if (n_workers > MAX_WORKERS)
    n_workers = MAX_WORKERS;

  /* Don't create more workers than bytes (avoids empty ranges). */
  if ((uint64_t)n_workers > total_size)
    n_workers = (int)total_size;

  uint64_t chunk = total_size / (uint64_t)n_workers;

  for (int i = 0; i < n_workers; i++) {
    out[i].start = (uint64_t)i * chunk;
    out[i].resume_offset = 0;
    out[i].whole_file = false;
    out[i].unknown_size = false;

    if (i == n_workers - 1) {
      /* Last worker picks up the remainder. */
      out[i].end = total_size - 1;
    } else {
      out[i].end = (uint64_t)(i + 1) * chunk - 1;
    }
  }
  return n_workers;
}

int choose_worker_count(uint64_t total_size, int max_connections) {
  const uint64_t ONE_MB = 1024ULL * 1024ULL;

  if (max_connections < 1)
    max_connections = 1;
  if (max_connections > MAX_WORKERS)
    max_connections = MAX_WORKERS;

  if (total_size == 0)
    return 1;
  if (total_size < ONE_MB)
    return 1;
  if (total_size < 20 * ONE_MB)
    return max_connections < 4 ? max_connections : 4;
  return max_connections;
}

enum { MIN_SPLIT_SIZE = 256 * 1024 };

uint64_t segmenter_split_score(uint64_t remaining, uint64_t speed_bps,
                               uint64_t request_ms) {
  if (remaining < 2 * MIN_SPLIT_SIZE)
    return 0;
  const uint64_t initial_speed = 4 * 1024 * 1024;
  long double estimate = (long double)remaining * 1000 /
                         (speed_bps ? speed_bps : initial_speed);
  uint64_t duration = estimate >= UINT64_MAX ? UINT64_MAX : (uint64_t)estimate;
  return duration / 2 > request_ms ? duration : 0;
}

bool segmenter_split(ByteInterval *remaining, ByteInterval *tail) {
  uint64_t length = remaining->end - remaining->start;
  if (length < 2 * MIN_SPLIT_SIZE)
    return false;
  uint64_t midpoint = remaining->start + length / 2;
  *tail = (ByteInterval){midpoint, remaining->end};
  remaining->end = midpoint;
  return true;
}

size_t segmenter_reserve(ByteInterval *remaining, size_t requested,
                         uint64_t *offset) {
  uint64_t available = remaining->end - remaining->start;
  size_t reserved = available < requested ? (size_t)available : requested;
  *offset = remaining->start;
  remaining->start += reserved;
  return reserved;
}
