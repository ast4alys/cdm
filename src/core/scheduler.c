// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "scheduler.h"

#include "../core/queue_manager.h"
#include "../engine/engine_runner.h"
#include "../persistence/db.h"
#include "../platform/ipc_socket.h"
#include "../platform/sleep_inhibitor.h"
#include "../platform/spawn.h"
#include "../platform/thread.h"
#include "../platform/tray.h"
#include "../utils/config.h"
#include "../utils/i18n.h"
#include "../utils/log.h"
#include "../utils/notify.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#define SCHEDULER_MAX_WORKERS 64

typedef struct {
  dm_thread_t thread;
  SleepInhibitor inhibitor;
  Download *download;
  uint32_t download_id;
  _Atomic bool done;
  bool in_use;
} SchedulerWorker;

static SchedulerWorker g_workers[SCHEDULER_MAX_WORKERS];
static time_t last_usage_prune;

/* Queue ownership can change when a queue is deleted. Hold the queue lock
 * while attributing the checkpoint so the FK and in-memory ID agree. */
static void checkpoint_usage_locked(Download *dl, time_t now) {
  uint64_t bytes = atomic_exchange(&dl->bandwidth.received, 0);
  if (bytes &&
      db_record_queue_usage(dl->queue_id ? dl->queue_id : 1, now, bytes) != 0) {
    atomic_fetch_add(&dl->bandwidth.received, bytes);
    LOG_WARN("Could not checkpoint transfer usage for download %u", dl->id);
  }
}

/* Helpers */

/**
 * Return the filename component of `path` (everything after the last
 * '/' or '\').
 */
static const char *basename_of(const char *path) {
  const char *slash = strrchr(path, '/');
#ifdef _WIN32
  const char *bslash = strrchr(path, '\\');
  if (bslash && (!slash || bslash > slash))
    slash = bslash;
#endif
  return slash ? slash + 1 : path;
}

/**
 * Calculate the backoff delay (seconds) for retry attempt `attempt`
 * (1‑based).  Uses base delay and cap from the configuration.
 */
static int retry_backoff_seconds(int attempt) {
  int base = config_get_retry_base_delay_sec();
  int max_delay = config_get_retry_max_delay_sec();
  int shift = attempt - 1;
  if (shift > 30)
    shift = 30; // prevent overflow on huge attempt counts
  int delay = base << shift;
  return (delay > max_delay || delay < 0) ? max_delay : delay;
}

/**
 * The actual download worker thread.
 *
 * Runs the engine for the given download and handles the result
 * (completion, cancel, pause, retry, permanent error).
 */
static int download_thread_fn(void *arg) {
  Download *dl = (Download *)arg;

  LOG_INFO("Starting download %u", dl->id);
  int rc = engine_run_download(dl);

  bool canceled = atomic_load(&dl->cancel_requested);
  bool paused = atomic_load(&dl->pause_requested);

  if (rc == 0 && !canceled && !paused) {
    if (db_update_status(dl->id, "DONE") != 0) {
      queue_manager_update_status(dl->id, DOWNLOAD_ERROR);
      ipc_broadcast_status(dl->id, "Error", dl->progress);
      LOG_ERROR("Could not persist completion of download %u", dl->id);
      return -1;
    }
    if (dl->last_error[0])
      queue_manager_set_site_error(dl->id, "");
    dm_mutex_t *mutex = queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    dl->chunk_count = 0;
    dl->retry_count = 0;
    dl->next_retry_at = 0;
    db_delete_chunks(dl->id);
    dm_mutex_unlock(mutex);
    queue_manager_update_status(dl->id, DOWNLOAD_DONE);
    ipc_broadcast_status(dl->id, "Done", 1.0f);
    LOG_INFO("Download %u completed", dl->id);
    dm_notify_send(tr("notify.download_complete"), basename_of(dl->dest_path),
                   DM_NOTIFY_INFO);
    return 0;
  }

  if (canceled && rc != -6) {
    LOG_INFO("Download %u canceled", dl->id);
    int removed = queue_manager_remove_owned_output(dl);
    if (removed != 0)
      LOG_WARN("Could not remove owned output for download %u", dl->id);
    queue_manager_clear_resume_state(dl->id);
    db_delete_chunks(dl->id);
    if (removed == 0)
      db_update_total_size(dl->id, 0);
    db_update_status(dl->id, "CANCELED");
    queue_manager_update_status(dl->id, DOWNLOAD_CANCELED);
    ipc_broadcast_status(dl->id, "Canceled", 0.0f);
    return rc;
  }

  if (paused && rc != -6) {
    LOG_INFO("Download %u paused", dl->id);
    db_update_status(dl->id, "PAUSED");
    queue_manager_update_status(dl->id, DOWNLOAD_PAUSED);
    ipc_broadcast_status(dl->id, "Paused", dl->progress);
    return rc;
  }

  if (rc == ENGINE_PARTIAL_CAPTURE) {
    dl->retry_count = 0;
    dl->next_retry_at = 0;
    queue_manager_set_site_error(dl->id,
        "Partial capture: the live window advanced past a missing segment");
    db_update_status(dl->id, "ERROR");
    queue_manager_update_status(dl->id, DOWNLOAD_ERROR);
    ipc_broadcast_status(dl->id, "Partial capture", dl->progress);
    dm_notify_send(tr("notify.download_failed"), basename_of(dl->dest_path),
                   DM_NOTIFY_ERROR);
    return rc;
  }

  /* Verification failure (checksum / size mismatch) – not retryable. */
  if (rc == -2) {
    dl->retry_count = 0;
    dl->next_retry_at = 0;
    queue_manager_update_status(dl->id, DOWNLOAD_ERROR);
    db_update_status(dl->id, "ERROR");
    queue_manager_set_site_error(dl->id, "Checksum or size verification failed");
    ipc_broadcast_status(dl->id, "Verification failed", dl->progress);
    LOG_WARN("Download %u failed verification – not retrying, file removed",
             dl->id);
    dm_notify_send(tr("notify.download_failed"), basename_of(dl->dest_path),
                   DM_NOTIFY_ERROR);
    return rc;
  }

  if (rc == -3 || rc == -4 || rc == -5 || rc == -6 || rc == -8 || rc == -9 ||
      rc == -10 || rc == ENGINE_ADDRESS_EXPIRED || rc == ENGINE_PROXY_AUTH_REQUIRED ||
      rc == ENGINE_YOUTUBE_CONTEXT_REQUIRED) {
    dl->retry_count = 0;
    dl->next_retry_at = 0;
    if (rc == ENGINE_ADDRESS_EXPIRED) {
      char reason[256];
      if (!queue_manager_get_error(dl->id, reason, sizeof(reason)) ||
          !strstr(reason, DOWNLOAD_ADDRESS_EXPIRED_ERROR))
        queue_manager_set_site_error(dl->id, DOWNLOAD_ADDRESS_EXPIRED_ERROR);
    }
    if (rc == ENGINE_PROXY_AUTH_REQUIRED)
      queue_manager_set_site_error(
          dl->id, "Proxy authentication required (HTTP 407). Check the proxy settings and credentials.");
    if (rc == -5)
      queue_manager_set_site_error(dl->id, "Fresh browser session required");
    if (rc == -8)
      queue_manager_set_site_error(dl->id, "External site downloads are no longer supported");
    if (rc == -6) {
      char detail[256];
      if (!queue_manager_get_error(dl->id, detail, sizeof(detail)) || !detail[0])
        queue_manager_set_site_error(dl->id, "Blocked by scanner");
    }
    if (rc == -9 || rc == -10) {
      char reason[256];
      if (!queue_manager_get_error(dl->id, reason, sizeof(reason)) || !reason[0])
        queue_manager_set_site_error(dl->id, rc == -10
          ? "Manifest request failed" : "Unsupported media manifest");
    }
    queue_manager_update_status(dl->id, DOWNLOAD_ERROR);
    db_update_status(dl->id, "ERROR");
    ipc_broadcast_status(dl->id, rc == ENGINE_ADDRESS_EXPIRED ? "Address expired" : rc == -10 ? "Manifest unavailable" :
                          rc == -9 ? "Unsupported media" :
                          rc == -8 ? "Unsupported site download" :
                          rc == -6 ? "Blocked by scanner" :
                          rc == -5 ? "Fresh browser session required" : "Error",
                          dl->progress);
    LOG_WARN("Download %u failed — %s, not retrying: %s", dl->id,
             rc == ENGINE_ADDRESS_EXPIRED ? "address expired" :
             rc == ENGINE_PROXY_AUTH_REQUIRED ? "proxy authentication required" :
             rc == -10 ? "manifest unavailable" :
             rc == ENGINE_YOUTUBE_CONTEXT_REQUIRED ? "fresh YouTube playback context required" :
             rc == -9 ? "unsupported media manifest" :
             rc == -8 ? "external site downloads are unsupported" :
             rc == -6 ? "blocked by scanner" :
             rc == -5 ? "fresh browser session required" :
             rc == -4 ? "resume file is missing" : "destination already exists",
             dl->dest_path);
    dm_notify_send(tr("notify.download_failed"), basename_of(dl->dest_path),
                   DM_NOTIFY_ERROR);
    return rc;
  }

  /* Retryable failure – backoff and re‑queue if attempts remain. */
  if (dl->retry_count < config_get_retry_max_attempts()) {
    dl->retry_count++;
    int delay = retry_backoff_seconds(dl->retry_count);
    time_t retry_at = time(NULL) + delay;
    if (dl->next_retry_at < retry_at)
      dl->next_retry_at = retry_at;
    queue_manager_update_status(dl->id, DOWNLOAD_QUEUED);
    db_update_status(dl->id, "QUEUED");
    ipc_broadcast_status(dl->id, "Retrying", dl->progress);
    LOG_WARN("Download %u failed, retrying in %.0fs (attempt %d/%d)", dl->id,
             difftime(dl->next_retry_at, time(NULL)), dl->retry_count,
             config_get_retry_max_attempts());
    return rc;
  }

  /* All retries exhausted – mark as resumable error. */
  dl->retry_count = 0;
  dl->next_retry_at = 0;
  queue_manager_update_status(dl->id, DOWNLOAD_ERROR);
  db_update_status(dl->id, "ERROR");
  ipc_broadcast_status(dl->id, "Error", dl->progress);
  LOG_WARN("Download %u failed (resumable)", dl->id);
  dm_notify_send(tr("notify.download_failed"), basename_of(dl->dest_path),
                 DM_NOTIFY_ERROR);
  return rc;
}

static void update_inhibitor_locked(SchedulerWorker *worker) {
  Download *dl = worker->download;
  Queue queue;
  bool active = dl->status == DOWNLOAD_ACTIVE &&
                !atomic_load(&dl->pause_requested) &&
                !atomic_load(&dl->cancel_requested) &&
                queue_get(dl->queue_id ? dl->queue_id : 1, &queue) == 0 &&
                queue.rules.keep_awake;
  sleep_inhibitor_set(&worker->inhibitor, active);
}

static int scheduler_worker_fn(void *arg) {
  SchedulerWorker *worker = (SchedulerWorker *)arg;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  update_inhibitor_locked(worker);
  dm_mutex_unlock(mutex);
  int result = download_thread_fn(worker->download);
  dm_mutex_lock(mutex);
  sleep_inhibitor_set(&worker->inhibitor, false);
  atomic_store(&worker->done, true);
  dm_mutex_unlock(mutex);
  return result;
}

static void reap_finished_workers(void) {
  for (int i = 0; i < SCHEDULER_MAX_WORKERS; i++) {
    SchedulerWorker *worker = &g_workers[i];
    if (!worker->in_use || !atomic_load(&worker->done))
      continue;
    dm_thread_join(&worker->thread, NULL);
    dm_mutex_t *mutex = (dm_mutex_t *)queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    checkpoint_usage_locked(worker->download, time(NULL));
    worker->download->worker_owned = false;
    queue_manager_finish_media_refresh_locked(worker->download);
    worker->download = NULL;
    dm_mutex_unlock(mutex);
    worker->download_id = 0;
    worker->in_use = false;
  }
}

/* Public API */

static int parse_schedule_time(const char value[6]) {
  if (strnlen(value, 6) != 5 || value[2] != ':' ||
      value[0] < '0' || value[0] > '9' ||
      value[1] < '0' || value[1] > '9' ||
      value[3] < '0' || value[3] > '9' ||
      value[4] < '0' || value[4] > '9')
    return -1;
  int hour = (value[0] - '0') * 10 + value[1] - '0';
  int minute = (value[3] - '0') * 10 + value[4] - '0';
  return hour < 24 && minute < 60 ? hour * 60 + minute : -1;
}

SchedulerQueueState scheduler_queue_state(const Queue *queue, time_t now) {
  if (!queue)
    return SCHEDULED_IDLE;
  bool all_day = !queue->schedule_start[0] && !queue->schedule_stop[0];
  if (all_day && !queue->rules.weekdays && !queue->rules.date[0])
    return SCHEDULE_ALWAYS;
  int start = parse_schedule_time(queue->schedule_start);
  int stop = parse_schedule_time(queue->schedule_stop);
  if (!all_day && (start < 0 || stop < 0 || start == stop))
    return SCHEDULED_IDLE;
  struct tm local;
  if (!dm_local_time(now, &local))
    return SCHEDULED_IDLE;
  int minute = local.tm_hour * 60 + local.tm_min;
  /* An overnight window belongs to its local start date, even across DST. */
  if (!all_day && start > stop && minute < stop) {
    local.tm_mday--;
    local.tm_hour = 12;
    local.tm_isdst = -1;
    if (mktime(&local) == (time_t)-1)
      return SCHEDULED_IDLE;
  }
  if (queue->rules.weekdays &&
      !(queue->rules.weekdays & (1u << ((local.tm_wday + 6) % 7))))
    return SCHEDULED_IDLE;
  if (queue->rules.date[0]) {
    char date[16];
    if (!strftime(date, sizeof(date), "%Y-%m-%d", &local) ||
        strcmp(date, queue->rules.date))
      return SCHEDULED_IDLE;
  }
  if (all_day)
    return SCHEDULED_ACTIVE;
  bool active = start < stop ? minute >= start && minute < stop
                             : minute >= start || minute < stop;
  return active ? SCHEDULED_ACTIVE : SCHEDULED_IDLE;
}

void scheduler_schedule_tick_at(time_t now) {
  Queue *queues = NULL;
  size_t count = 0;
  if (queue_list(&queues, &count) != 0) {
    LOG_WARN("Could not evaluate queue schedules");
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    SchedulerQueueState state = scheduler_queue_state(&queues[i], now);
    uint32_t resumed_ids[SCHEDULER_MAX_WORKERS];
    int resumed = queue_manager_apply_schedule(
        queues[i].id,
        state != SCHEDULED_IDLE && db_queue_quota_available(&queues[i], now),
        resumed_ids, SCHEDULER_MAX_WORKERS);
    for (int j = 0; j < resumed; ++j)
      ipc_broadcast_status(resumed_ids[j], "QUEUED", 0.0f);
  }
  free(queues);
}

void scheduler_post_actions_tick_at(time_t now) {
  if (now == (time_t)-1)
    return;
  Queue *queues = NULL;
  size_t count = 0;
  if (queue_list(&queues, &count) != 0) {
    LOG_WARN("Could not evaluate queue post-actions");
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    Queue *queue = &queues[i];
    if (!config_post_action_enabled(queue->post_action))
      continue;
    if (strcmp(queue->post_action, "command") == 0 &&
        !queue->post_action_arg[0])
      continue;
    int due = db_queue_post_action_due(queue->id, (int64_t)now);
    if (due < 0)
      LOG_WARN("Could not evaluate post-action for queue %u", queue->id);
    else if (due > 0) {
      int result = spawn_post_action(queue->post_action, queue->post_action_arg);
      if (result != 0)
        LOG_WARN("Queue %u post-action %s failed (error %d)",
                 queue->id, queue->post_action, result);
    }
  }
  free(queues);
}

void scheduler_tick(void) {
  time_t now = time(NULL);
  scheduler_post_actions_tick_at(now);
  reap_finished_workers();
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  for (int i = 0; i < SCHEDULER_MAX_WORKERS; ++i) {
    if (!g_workers[i].in_use)
      continue;
    Download *dl = g_workers[i].download;
    checkpoint_usage_locked(dl, now);
    if (!atomic_load(&g_workers[i].done))
      update_inhibitor_locked(&g_workers[i]);
  }
  dm_mutex_unlock(mutex);
  if (last_usage_prune / 60 != now / 60) {
    db_prune_queue_usage(now);
    last_usage_prune = now;
  }
  scheduler_schedule_tick_at(now);
  dm_mutex_lock(mutex);
  int active_count = queue_manager_count_by_status_locked(DOWNLOAD_ACTIVE);
  int max_active = config_get_max_concurrent_downloads();
  Download *next_dl = NULL;

  if (active_count < max_active) {
    next_dl = queue_manager_find_next_queued();
    if (next_dl != NULL) {
      next_dl->transfer_metrics =
          (DownloadTransferMetrics){.eta_seconds = UINT64_MAX};
      next_dl->estimated_total_size = 0;
      next_dl->status = DOWNLOAD_ACTIVE;
      next_dl->worker_owned = true;
      next_dl->next_retry_at = 0; // not needed once running
    }
  }

  dm_mutex_unlock(mutex);

  if (next_dl != NULL) {
    SchedulerWorker *worker = NULL;
    for (int i = 0; i < SCHEDULER_MAX_WORKERS; i++) {
      if (!g_workers[i].in_use) {
        worker = &g_workers[i];
        break;
      }
    }

    if (worker != NULL) {
      worker->download = next_dl;
      worker->download_id = next_dl->id;
      atomic_store(&worker->done, false);
      worker->in_use = true;
    }

    if (worker != NULL &&
        dm_thread_create(&worker->thread, scheduler_worker_fn, worker) == 0) {
      return;
    }

    if (worker != NULL) {
      worker->download = NULL;
      worker->download_id = 0;
      worker->in_use = false;
    }

    {
      /* rollback on thread creation failure */
      dm_mutex_lock(mutex);
      next_dl->status = DOWNLOAD_QUEUED;
      next_dl->worker_owned = false;
      dm_mutex_unlock(mutex);
    }
  }
}

void scheduler_shutdown(void) {
  for (int i = 0; i < SCHEDULER_MAX_WORKERS; i++) {
    SchedulerWorker *worker = &g_workers[i];
    if (worker->in_use)
      queue_manager_pause(worker->download_id);
  }

  for (int i = 0; i < SCHEDULER_MAX_WORKERS; i++) {
    SchedulerWorker *worker = &g_workers[i];
    if (!worker->in_use)
      continue;
    dm_thread_join(&worker->thread, NULL);
    dm_mutex_t *mutex = (dm_mutex_t *)queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    checkpoint_usage_locked(worker->download, time(NULL));
    worker->download->worker_owned = false;
    worker->download = NULL;
    dm_mutex_unlock(mutex);
    worker->download_id = 0;
    worker->in_use = false;
  }
  queue_manager_clear_browser_contexts();
}

DownloadTransferMetrics scheduler_advance_transfer_metrics(
    DownloadTransferMetrics previous, uint64_t bytes_received,
    uint64_t total_bytes, uint64_t now_ms) {
  DownloadTransferMetrics next = previous;
  next.sampled_bytes = bytes_received;
  next.sampled_at_ms = now_ms;
  next.eta_seconds = UINT64_MAX;

  if (previous.sampled_at_ms == 0 || now_ms <= previous.sampled_at_ms ||
      bytes_received < previous.sampled_bytes) {
    next.speed_bps = 0;
    return next;
  }

  uint64_t delta_bytes = bytes_received - previous.sampled_bytes;
  uint64_t elapsed_ms = now_ms - previous.sampled_at_ms;
  long double instant =
      ((long double)delta_bytes * 1000.0L) / (long double)elapsed_ms;
  uint64_t instantaneous =
      instant >= (long double)UINT64_MAX ? UINT64_MAX : (uint64_t)instant;
  if (previous.speed_bps == 0)
    next.speed_bps = instantaneous;
  else {
    // Keep the EMA's time constant independent of the scheduler tick rate.
    long double retained = 2700.0L / (2700.0L + elapsed_ms);
    long double smoothed = retained * previous.speed_bps + (1.0L - retained) * instantaneous;
    next.speed_bps = smoothed >= (long double)UINT64_MAX ? UINT64_MAX : (uint64_t)smoothed;
  }

  if (total_bytes > 0 && next.speed_bps > 0) {
    uint64_t remaining =
        bytes_received >= total_bytes ? 0 : total_bytes - bytes_received;
    next.eta_seconds = remaining / next.speed_bps +
                       (remaining % next.speed_bps != 0);
  }
  return next;
}

void scheduler_report_progress(void) {
  int64_t now_ms = dm_monotonic_ms();
  DownloadProgressSnapshot snaps[64];
  int n = queue_manager_snapshot_active_progress(snaps, 64);
  uint64_t tray_received = 0, tray_total = 0;
  bool unknown_total = false;
  for (int i = 0; i < n; i++) {
    tray_received = UINT64_MAX - tray_received < snaps[i].bytes_downloaded
                        ? UINT64_MAX
                        : tray_received + snaps[i].bytes_downloaded;
    if (snaps[i].total_size == 0)
      unknown_total = true;
    else
      tray_total = UINT64_MAX - tray_total < snaps[i].total_size
                       ? UINT64_MAX
                       : tray_total + snaps[i].total_size;
    if (now_ms >= 0) {
      uint64_t eta_total = snaps[i].total_size;
      if (!eta_total && snaps[i].estimated_total_size > snaps[i].bytes_downloaded)
        eta_total = snaps[i].estimated_total_size;
      DownloadTransferMetrics metrics = scheduler_advance_transfer_metrics(
          snaps[i].transfer_metrics, snaps[i].bytes_downloaded, eta_total,
          (uint64_t)now_ms);
      queue_manager_set_transfer_metrics(snaps[i].id, metrics);
    }
    float progress = 0.0f;
    if (snaps[i].total_size > 0) {
      progress = (float)((double)snaps[i].bytes_downloaded /
                         (double)snaps[i].total_size);
    }
    ipc_broadcast_status(snaps[i].id, "Downloading", progress);
  }

  tray_set_progress(tray_received, unknown_total ? 0 : tray_total);
}
