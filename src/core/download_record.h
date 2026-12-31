// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef CORE_DOWNLOAD_RECORD_H
#define CORE_DOWNLOAD_RECORD_H

#include <stdint.h>

/* SHA-256 hex for the root, video, audio and caption manifests. */
#define STREAM_LAYOUT_SIZE 257
#define DOWNLOAD_ADDRESS_EXPIRED_ERROR "Address expired · Refresh download address"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint32_t id;
  char url[2048];
  char dest_path[1024];
  char status[16];
  float progress;
  uint64_t total_size; // internal row field; only type 36 serializes it
  uint32_t category_id; // internal DB row; only the versioned page serializes it
  uint32_t media_kind; // internal; only export page v1 serializes it
  uint32_t site_grab; // internal; only export page v1 serializes it
  uint32_t requires_browser_context; // internal; only export page v1 serializes it
  char last_error[256]; // internal; only list page with category v2 serializes it
} DownloadListRecord;

/* Daemon-owned transfer sample; queue mutex protects every read/write. */
typedef struct {
  uint64_t sampled_bytes;
  uint64_t sampled_at_ms; // CLOCK_MONOTONIC milliseconds; 0 = no sample
  uint64_t speed_bps; // exponential moving average, alpha = 0.3
  uint64_t eta_seconds; // UINT64_MAX = unknown
} DownloadTransferMetrics;

typedef struct {
  uint8_t weekdays; /* Monday is bit zero. Zero means every day. */
  uint8_t keep_awake;
  char date[11]; /* optional local YYYY-MM-DD start date */
  uint8_t reserved[3];
  int64_t hourly_bytes;
  int64_t daily_bytes;
} QueueRules;

typedef struct {
  uint32_t id;
  char name[128];
  int priority;
  int max_concurrent; // 0 = no per-queue limit
  char schedule_start[6]; // HH:MM or empty
  char schedule_stop[6];
  char post_action[16];
  char post_action_arg[512];
  int64_t created_at; // Unix seconds
  /* Version 2 queue record. The original IPC prefix ends before rules. */
  QueueRules rules;
} Queue;

#ifdef __cplusplus
}
#endif

#endif /* CORE_DOWNLOAD_RECORD_H */
