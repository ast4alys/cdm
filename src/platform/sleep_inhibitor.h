// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>

#include <stdint.h>
#include <time.h>

/* Zero-initialized per worker. Caller serializes changes. */
typedef struct {
  uintptr_t handle;
  time_t retry;
} SleepInhibitor;

void sleep_inhibitor_set(SleepInhibitor *inhibitor, bool active);
