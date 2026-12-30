// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "worker_pool.h"

#include "../platform/bandwidth.h"
#include "../platform/curl_stream.h"
#include "../platform/file_io.h"
#include "../platform/thread.h"

#include <curl/curl.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif

#include "../utils/log.h"
#include "../utils/redact.h"

/* RebalancePool – internal slot type */

typedef struct {
  uint64_t start;
  _Atomic uint64_t write_pos;      // next byte to write
  _Atomic uint64_t live_end;       // exclusive upper bound (may shrink)
  _Atomic bool claimed;            // currently assigned to a worker
  _Atomic bool exhausted;          // write_pos == live_end
  _Atomic uint64_t *progress_slot; // shared with the parent chunk
} PoolSlot;

struct RebalancePool {
  dm_mutex_t mutex;
  PoolSlot slots[MAX_WORKERS];
  int slot_count;
  uint64_t min_steal_bytes;
  RebalanceSplitFn on_split;
  RebalanceMutationLockFn lock_mutation;
  RebalanceMutationLockFn unlock_mutation;
  void *userdata;
  _Atomic uint64_t **progress_slots;
};

/* RebalancePool – public API */

RebalancePool *rebalance_pool_create(const Range *ranges, int n_ranges,
                                     _Atomic uint64_t **progress_slots,
                                     uint64_t min_steal_bytes,
                                     RebalanceSplitFn on_split,
                                     RebalanceMutationLockFn lock_mutation,
                                     RebalanceMutationLockFn unlock_mutation,
                                     void *userdata) {
  RebalancePool *pool = calloc(1, sizeof(RebalancePool));
  if (!pool) {
    LOG_ERROR("out of memory for %d range(s)",
              n_ranges);
    return NULL;
  }

  dm_mutex_init(&pool->mutex);
  pool->min_steal_bytes = min_steal_bytes;
  pool->on_split = on_split;
  pool->lock_mutation = lock_mutation;
  pool->unlock_mutation = unlock_mutation;
  pool->userdata = userdata;
  pool->progress_slots = progress_slots;
  pool->slot_count = (n_ranges > MAX_WORKERS) ? MAX_WORKERS : n_ranges;

  for (int i = 0; i < pool->slot_count; i++) {
    pool->slots[i].start = ranges[i].start + ranges[i].resume_offset;
    atomic_init(&pool->slots[i].write_pos, pool->slots[i].start);
    atomic_init(&pool->slots[i].live_end, ranges[i].end + 1);
    atomic_init(&pool->slots[i].claimed, true);
    atomic_init(&pool->slots[i].exhausted, false);
    pool->slots[i].progress_slot = progress_slots ? progress_slots[i] : NULL;
  }
  return pool;
}

void rebalance_pool_destroy(RebalancePool *pool) {
  if (!pool)
    return;
  dm_mutex_destroy(&pool->mutex);
  free(pool);
}

/* RebalancePool – internal helpers */

/**
 * Attempt to acquire a pool slot for an idle worker.
 *
 * First checks for unclaimed non‑exhausted slots, then finds the busiest
 * slot and steals its tail if enough bytes remain.
 *
 * @return slot index (≥ 0) and fills *out_range, *out_progress_slot,
 *         or -1 if nothing worth stealing.
 */
static int rebalance_pool_acquire(RebalancePool *pool, Range *out_range,
                                  _Atomic uint64_t **out_progress_slot) {
  if (!pool)
    return -1;

  /* Always take the mutation lock first so concurrent splits are observed
   * by the callback in the same order as the pool's slot changes. */
  if (pool->lock_mutation)
    pool->lock_mutation(pool->userdata);
  dm_mutex_lock(&pool->mutex);

  /* 1. Pick up an orphaned slot (should be rare). */
  for (int i = 0; i < pool->slot_count; i++) {
    if (!atomic_load(&pool->slots[i].exhausted) &&
        !atomic_load(&pool->slots[i].claimed)) {
      atomic_store(&pool->slots[i].claimed, true);
      out_range->start = atomic_load(&pool->slots[i].write_pos);
      out_range->end = atomic_load(&pool->slots[i].live_end) - 1;
      out_range->resume_offset = 0;
      out_range->whole_file = false;
      out_range->unknown_size = false;
      *out_progress_slot = pool->slots[i].progress_slot;
      dm_mutex_unlock(&pool->mutex);
      if (pool->unlock_mutation)
        pool->unlock_mutation(pool->userdata);
      return i;
    }
  }

  /* 2. Find the busiest claimed, non‑exhausted slot. */
  int victim = -1;
  uint64_t victim_remaining = 0;
  for (int i = 0; i < pool->slot_count; i++) {
    if (atomic_load(&pool->slots[i].exhausted))
      continue;
    if (!atomic_load(&pool->slots[i].claimed))
      continue;
    uint64_t wp = atomic_load(&pool->slots[i].write_pos);
    uint64_t le = atomic_load(&pool->slots[i].live_end);
    uint64_t remaining = (le > wp) ? (le - wp) : 0;
    if (remaining > victim_remaining) {
      victim_remaining = remaining;
      victim = i;
    }
  }

  if (victim == -1 || victim_remaining < pool->min_steal_bytes ||
      pool->slot_count >= MAX_WORKERS) {
    dm_mutex_unlock(&pool->mutex);
    if (pool->unlock_mutation)
      pool->unlock_mutation(pool->userdata);
    return -1;
  }

  /* 3. Split the victim at its midpoint. */
  uint64_t wp = atomic_load(&pool->slots[victim].write_pos);
  uint64_t le = atomic_load(&pool->slots[victim].live_end);
  uint64_t split = wp + (le - wp) / 2;

  atomic_store(&pool->slots[victim].live_end, split);

  int new_idx = pool->slot_count++;
  pool->slots[new_idx].start = split;
  atomic_init(&pool->slots[new_idx].write_pos, split);
  atomic_init(&pool->slots[new_idx].live_end, le);
  atomic_init(&pool->slots[new_idx].claimed, true);
  atomic_init(&pool->slots[new_idx].exhausted, false);
  pool->slots[new_idx].progress_slot = NULL;

  uint64_t victim_start = pool->slots[victim].start;
  dm_mutex_unlock(&pool->mutex);

  if (pool->on_split)
    pool->on_split(pool->userdata, victim_start, split, le);

  dm_mutex_lock(&pool->mutex);
  if (pool->progress_slots)
    pool->slots[new_idx].progress_slot = pool->progress_slots[new_idx];

  out_range->start = split;
  out_range->end = le - 1;
  out_range->resume_offset = 0;
  out_range->whole_file = false;
  out_range->unknown_size = false;
  *out_progress_slot = pool->slots[new_idx].progress_slot;

  dm_mutex_unlock(&pool->mutex);
  if (pool->unlock_mutation)
    pool->unlock_mutation(pool->userdata);
  return new_idx;
}

/**
 * Mark a slot as exhausted and release its claim.
 */
static void rebalance_pool_mark_done(RebalancePool *pool, int slot_index) {
  if (!pool)
    return;
  dm_mutex_lock(&pool->mutex);
  atomic_store(&pool->slots[slot_index].exhausted, true);
  atomic_store(&pool->slots[slot_index].claimed, false);
  dm_mutex_unlock(&pool->mutex);
}

/* Worker context & callbacks */

typedef struct {
  const char *url;
  Range range; // current segment assignment
  FileHandle fd;
  _Atomic uint64_t bytes_done; // bytes written for this segment
  bool succeeded;
  _Atomic uint64_t *download_bytes_done;
  _Atomic bool *cancel_flag;
  _Atomic bool *pause_flag;
  _Atomic uint64_t *chunk_progress_slot;
  int total_workers;
  uint64_t speed_limit_bps;
  const RequestContext *request_ctx;
  WorkerAsset *asset;
  RebalancePool *pool;
  int slot_index;
  uint32_t download_id;
  bool truncated; // stopped early due to rebalance shrink
  bool range_invalidated;
  bool range_rejected, output_error, disk_full;
  bool range_header_seen, range_header_valid;
  long response_status;
  int64_t last_asset_receive_us;
  int64_t asset_timeout_us;
} WorkerContext;

/* The write callback can spend longer than the network timeout pacing a
 * single curl buffer. Start the idle clock again when it returns to curl. */
static int asset_progress(void *arg, curl_off_t total, curl_off_t received,
                          curl_off_t upload_total, curl_off_t uploaded) {
  (void)total;
  (void)received;
  (void)upload_total;
  (void)uploaded;
  WorkerContext *ctx = arg;
  return dm_monotonic_us() - ctx->last_asset_receive_us > ctx->asset_timeout_us;
}

static bool strict_range(const WorkerContext *ctx) {
  return !ctx->range.whole_file &&
         (ctx->asset || (ctx->request_ctx && ctx->request_ctx->required_range_total));
}

static bool worker_stop_requested(const WorkerContext *ctx) {
  return (ctx->cancel_flag && atomic_load(ctx->cancel_flag)) ||
         (ctx->pause_flag && atomic_load(ctx->pause_flag));
}

static bool header_value_matches(const char *value, size_t length,
                                 const char *expected, size_t expected_length,
                                 bool ignore_case) {
  while (length && (*value == ' ' || *value == '\t')) {
    value++;
    length--;
  }
  while (length && memchr(" \t\r\n", value[length - 1], 4))
    length--;
  return length == expected_length &&
         (ignore_case ? strncasecmp(value, expected, length) == 0
                      : memcmp(value, expected, length) == 0);
}

static bool range_header_matches(const WorkerContext *ctx, const char *value,
                                 size_t length) {
  char expected[96];
  uint64_t required = ctx->request_ctx ? ctx->request_ctx->required_range_total : 0;
  int n = snprintf(expected, sizeof(expected), "bytes %llu-%llu/",
                   (unsigned long long)(ctx->range.start + ctx->range.resume_offset),
                   (unsigned long long)ctx->range.end);
  if (n <= 0 || (size_t)n >= sizeof(expected))
    return false;
  if (required) {
    int suffix = snprintf(expected + n, sizeof(expected) - (size_t)n, "%llu",
                          (unsigned long long)required);
    return suffix > 0 && (size_t)suffix < sizeof(expected) - (size_t)n &&
           header_value_matches(value, length, expected, (size_t)n + (size_t)suffix, true);
  }
  while (length && (*value == ' ' || *value == '\t')) {
    value++;
    length--;
  }
  while (length && memchr(" \t\r\n", value[length - 1], 4))
    length--;
  if (length <= (size_t)n || strncasecmp(value, expected, (size_t)n) != 0)
    return false;
  uint64_t total = 0;
  for (size_t i = (size_t)n; i < length; i++) {
    unsigned char digit = (unsigned char)value[i];
    if (digit < '0' || digit > '9' || total > (UINT64_MAX - (digit - '0')) / 10)
      return false;
    total = total * 10 + (digit - '0');
  }
  return total > ctx->range.end;
}

static size_t worker_header_callback(char *data, size_t size, size_t nmemb,
                                     void *userdata) {
  WorkerContext *ctx = (WorkerContext *)userdata;
  size_t total = size * nmemb;
  if (total >= 12 && memcmp(data, "HTTP/", 5) == 0) {
    char line[64];
    size_t length = total < sizeof(line) - 1 ? total : sizeof(line) - 1;
    memcpy(line, data, length);
    line[length] = '\0';
    long status = 0;
    (void)sscanf(line, "HTTP/%*s %ld", &status);
    ctx->response_status = status;
    if (ctx->asset)
      memset(&ctx->asset->response, 0, sizeof(ctx->asset->response));
    ctx->range_header_seen = false;
    ctx->range_header_valid = false;
    if (status == 200 &&
        ctx->request_ctx && ctx->request_ctx->if_range &&
        !ctx->range.whole_file) {
      ctx->range_invalidated = true;
      return 0; // Stop before the full response can overwrite partial data.
    }
  }
  if (ctx->asset)
    curl_client_read_validators(&ctx->asset->response, data, total);
  if (strict_range(ctx) &&
      ctx->response_status == 206 && total >= 14 &&
      strncasecmp(data, "Content-Range:", 14) == 0) {
    ctx->range_header_valid =
        !ctx->range_header_seen && range_header_matches(ctx, data + 14, total - 14);
    ctx->range_header_seen = true;
  }
  if (strict_range(ctx) && ctx->response_status == 206 && ctx->request_ctx &&
      ctx->request_ctx->if_range && ctx->request_ctx->if_range[0]) {
    const char *validator = ctx->request_ctx->if_range;
    const char *header = validator[0] == '"' ? "ETag:" : "Last-Modified:";
    size_t name_len = strlen(header);
    if (total >= name_len && strncasecmp(data, header, name_len) == 0 &&
        !header_value_matches(data + name_len, total - name_len, validator,
                              strlen(validator), false)) {
      ctx->range_invalidated = true;
      return 0;
    }
  }
  return total;
}

/**
 * libcurl write callback.
 *
 * Writes received data to the correct file offset, respecting speed
 * limits and rebalancing boundaries.
 */
static size_t worker_write_callback(void *data, size_t size, size_t nmemb,
                                    void *userdata) {
  WorkerContext *ctx = (WorkerContext *)userdata;
  if (size && nmemb > SIZE_MAX / size)
    return 0;
  size_t total = size * nmemb;

  if (worker_stop_requested(ctx)) {
    return 0;
  }

  uint64_t done = atomic_load(&ctx->bytes_done);
  if (!ctx->range.unknown_size) {
    uint64_t length =
        ctx->range.end - ctx->range.start - ctx->range.resume_offset + 1;
    if (done > length || total > length - done)
      return 0;
  }
  if ((strict_range(ctx) &&
       (ctx->response_status != 206 || !ctx->range_header_valid)) ||
      (ctx->asset && ctx->range.whole_file && ctx->response_status != 200))
    return 0;

  if (!bandwidth_acquire_for_job(ctx->asset ? ctx->asset->limiter : NULL,
                                 ctx->asset ? ctx->asset->cap : NULL, NULL,
                                 total, ctx->cancel_flag, ctx->pause_flag, NULL))
    return 0;

  if (ctx->asset)
    ctx->last_asset_receive_us = dm_monotonic_us();
  uint64_t start = ctx->range.start + ctx->range.resume_offset;
  if (done > (uint64_t)INT64_MAX - start)
    return 0;
  uint64_t current_offset = start + done;

  size_t writable = total;
  if (ctx->pool) {
    uint64_t live_end =
        atomic_load(&ctx->pool->slots[ctx->slot_index].live_end);
    if (current_offset >= live_end) {
      ctx->truncated = true;
      return 0;
    }
    uint64_t allowed = live_end - current_offset;
    if ((uint64_t)writable > allowed) {
      writable = (size_t)allowed;
      ctx->truncated = true;
    }
  }

  bool compact = ctx->asset || (ctx->request_ctx && ctx->request_ctx->compact_range);
  uint64_t output_offset = compact ? current_offset - ctx->range.start : current_offset;
  if (file_pwrite(ctx->fd, data, writable, output_offset) != 0) {
    ctx->output_error = true;
#ifdef _WIN32
    ctx->disk_full = file_download_disk_full();
#endif
    return 0;
  }

  atomic_fetch_add(&ctx->bytes_done, writable);
  if (ctx->pool)
    atomic_fetch_add(&ctx->pool->slots[ctx->slot_index].write_pos, writable);
  if (ctx->download_bytes_done)
    atomic_fetch_add(ctx->download_bytes_done, writable);
  if (ctx->chunk_progress_slot)
    atomic_fetch_add(ctx->chunk_progress_slot, writable);

  return writable; // < total signals curl to stop
}

/**
 * Execute a single HTTP request for the current segment.
 */
static void run_one_segment(WorkerContext *ctx) {
  char log_url[2048];
  log_redact_url(ctx->url, log_url, sizeof(log_url));
  ctx->succeeded = false;
  ctx->truncated = false;
  atomic_store(&ctx->bytes_done, 0);

  CURL *curl = curl_easy_init();
  if (!curl) {
    LOG_ERROR("curl_easy_init failed for %s", log_url);
    return;
  }

  DownloadManagerConfig config;
  config_get(&config);
  const char *stream_origin = ctx->request_ctx ? ctx->request_ctx->stream_origin : NULL;
  CURLcode proxy_result = stream_origin ? CURLE_OK : curl_apply_proxy(curl, &config);
  if (proxy_result != CURLE_OK) {
    LOG_WARN("Could not configure proxy for worker: %s",
             curl_easy_strerror(proxy_result));
    curl_easy_cleanup(curl);
    return;
  }
  CURLcode auth_result = stream_origin ? CURLE_OK : curl_apply_origin_auth(curl, ctx->request_ctx);
  if (auth_result != CURLE_OK) {
    LOG_WARN("Could not configure authentication for worker: %s",
             curl_easy_strerror(auth_result));
    curl_easy_cleanup(curl);
    return;
  }

  curl_easy_setopt(curl, CURLOPT_URL, ctx->url);
  if (!ctx->range.whole_file) {
    char range_header[128];
    snprintf(range_header, sizeof(range_header), "%llu-%llu",
             (unsigned long long)(ctx->range.start + ctx->range.resume_offset),
             (unsigned long long)ctx->range.end);
    curl_easy_setopt(curl, CURLOPT_RANGE, range_header);
  }
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION,
                   ctx->request_ctx && ctx->request_ctx->sensitive ? 0L : 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, worker_write_callback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, ctx);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, worker_header_callback);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, ctx);
  curl_easy_setopt(curl, CURLOPT_USERAGENT,
                   ctx->request_ctx && ctx->request_ctx->user_agent
                       ? ctx->request_ctx->user_agent : config.user_agent);

  struct curl_slist *headers = NULL;
  if (ctx->request_ctx) {
    if (ctx->request_ctx->cookie && ctx->request_ctx->cookie[0])
      curl_easy_setopt(curl, CURLOPT_COOKIE, ctx->request_ctx->cookie);
    if (ctx->request_ctx->referrer && ctx->request_ctx->referrer[0])
      curl_easy_setopt(curl, CURLOPT_REFERER, ctx->request_ctx->referrer);
    headers = curl_client_build_headers(ctx->request_ctx->extra_headers);
    if (strict_range(ctx) && ctx->request_ctx->extra_headers &&
        ctx->request_ctx->extra_headers[0] && !headers) {
      curl_easy_cleanup(curl);
      return;
    }
    if (!ctx->range.whole_file && ctx->request_ctx->if_range &&
        ctx->request_ctx->if_range[0]) {
      char header[sizeof(((FileInfo *)0)->etag) + sizeof("If-Range: ")];
      snprintf(header, sizeof(header), "If-Range: %s",
               ctx->request_ctx->if_range);
      struct curl_slist *next = curl_slist_append(headers, header);
      if (!next) {
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return;
      }
      headers = next;
    }
  }
  if (ctx->asset && (ctx->asset->if_none_match || ctx->asset->if_modified_since)) {
    char header[sizeof(((FileInfo *)0)->etag) + sizeof("If-Modified-Since: ")];
    if (ctx->asset->if_none_match)
      snprintf(header, sizeof(header), "If-None-Match: %s", ctx->asset->if_none_match);
    else
      snprintf(header, sizeof(header), "If-Modified-Since: %s", ctx->asset->if_modified_since);
    struct curl_slist *next = curl_slist_append(headers, header);
    if (!next) {
      curl_slist_free_all(headers);
      curl_easy_cleanup(curl);
      return;
    }
    headers = next;
  }
  if (headers)
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  if (stream_origin && !curl_stream_configure(curl, stream_origin, ctx->url)) {
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return;
  }

  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME,
                   (long)config.transfer_timeout_sec);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                   (long)config.connect_timeout_sec);

  if (ctx->speed_limit_bps > 0) {
    curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE,
                     (curl_off_t)ctx->speed_limit_bps);
    long low_speed_limit = 1024L;
    if (ctx->speed_limit_bps < 1024) {
      low_speed_limit = (long)(ctx->speed_limit_bps / 2);
      if (low_speed_limit < 1)
        low_speed_limit = 1;
    }
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, low_speed_limit);
  } else {
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
  }

  if (ctx->asset && ctx->asset->http1 &&
      (curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1) != CURLE_OK ||
       curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L) != CURLE_OK)) {
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return;
  }

  if (ctx->asset) {
    ctx->asset_timeout_us = (int64_t)config.transfer_timeout_sec * 1000000;
    ctx->last_asset_receive_us = dm_monotonic_us();
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 0L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, asset_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, ctx);
  }
  CURLcode res = curl_perform_interruptible(curl, ctx->cancel_flag,
                                            ctx->pause_flag);

  long http_status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

  uint64_t intended_write_offset = ctx->range.start + ctx->range.resume_offset;
  uint64_t expected_bytes = ctx->range.end >= intended_write_offset
                                ? ctx->range.end - intended_write_offset + 1
                                : 0;
  if (ctx->pool && ctx->slot_index >= 0) {
    uint64_t live_end =
        atomic_load(&ctx->pool->slots[ctx->slot_index].live_end);
    expected_bytes = live_end > intended_write_offset
                         ? live_end - intended_write_offset
                         : 0;
  }
  bool ok_200 = (http_status == 200) &&
                (ctx->range.whole_file ||
                 (ctx->total_workers == 1 && intended_write_offset == 0));
  bool http_ok = (http_status == 206 && !ctx->range.whole_file) || ok_200 ||
                 (http_status == 204 && ctx->range.unknown_size);
  if (strict_range(ctx)) {
    http_ok = http_status == 206 && ctx->range_header_valid;
    ctx->range_rejected = http_status == 200 ||
                          (http_status == 206 && !ctx->range_header_valid);
  }
  bool exact_bytes = ctx->range.unknown_size ||
                     atomic_load(&ctx->bytes_done) == expected_bytes;

  ctx->succeeded = http_ok && exact_bytes &&
                   (res == CURLE_OK || ctx->truncated);

  if (ctx->asset) {
    ctx->asset->error = res;
    ctx->asset->not_modified =
        res == CURLE_OK && http_status == 304 &&
        (ctx->asset->if_none_match || ctx->asset->if_modified_since);
    ctx->succeeded = ctx->asset->not_modified ||
                     (ctx->succeeded && (http_status == 200 || http_status == 206));
    /* A changed conditional response may be shorter than the cached file. */
    if (ctx->succeeded && !ctx->asset->not_modified &&
        (ctx->asset->if_none_match || ctx->asset->if_modified_since) &&
        !file_handle_resize(ctx->fd, atomic_load(&ctx->bytes_done))) {
      ctx->output_error = true;
      ctx->succeeded = false;
    }
  }

  if (!ctx->succeeded && !worker_stop_requested(ctx)) {
    LOG_WARN("segment request failed url='%s' http=%ld curl=%s",
             log_url, http_status, curl_easy_strerror(res));
  }

  if (headers)
    curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
}

/**
 * Worker thread entry point – loops, acquiring new segments from the
 * rebalance pool until no work remains or a fatal error occurs.
 */
static int worker_thread_function(void *arg) {
  WorkerContext *ctx = (WorkerContext *)arg;
  bool overall_ok = true;
  char download_context[16];
  snprintf(download_context, sizeof(download_context), "%u", ctx->download_id);
  log_context_set("download", download_context);

  for (;;) {
    run_one_segment(ctx);

    if (!ctx->succeeded) {
      overall_ok = false;
      break;
    }

    if (ctx->pool)
      rebalance_pool_mark_done(ctx->pool, ctx->slot_index);

    if (!ctx->pool)
      break; // one-shot mode

    Range next_range;
    _Atomic uint64_t *next_progress_slot = NULL;
    int next_slot =
        rebalance_pool_acquire(ctx->pool, &next_range, &next_progress_slot);
    if (next_slot < 0)
      break;

    ctx->range = next_range;
    ctx->slot_index = next_slot;
    ctx->chunk_progress_slot = next_progress_slot;
  }

  ctx->succeeded = overall_ok;
  log_context_clear();
  return overall_ok ? 0 : -1;
}

/* Public API */

static WorkerPoolResult run_pool(
    const char *url, const Range *ranges, int n_workers, const char *dest_path,
#ifdef _WIN32
    const FileIdentity *identity,
#endif
    _Atomic uint64_t *total_bytes_downloaded, _Atomic bool *cancel_flag,
    _Atomic bool *pause_flag, _Atomic uint64_t **chunk_progress_slots,
    uint64_t total_speed_limit_bps, const RequestContext *ctx_in,
    RebalancePool *rebalance, uint32_t download_id, WorkerAsset *asset) {

  WorkerPoolResult result = {.all_succeeded = true,
                             .total_bytes_downloaded = 0};
  if (n_workers < 1 || n_workers > MAX_WORKERS || total_speed_limit_bps > INT64_MAX) {
    result.all_succeeded = false;
    return result;
  }
  for (int i = 0; i < n_workers; ++i) {
    if (ranges[i].end > INT64_MAX || ranges[i].start > ranges[i].end ||
        ranges[i].resume_offset > ranges[i].end - ranges[i].start) {
      result.all_succeeded = false;
      return result;
    }
  }

  bool compact = ctx_in && ctx_in->compact_range;
  if (compact && (n_workers != 1 || rebalance || !ctx_in->required_range_total ||
                  ranges[0].whole_file || ranges[0].unknown_size ||
                  ranges[0].end >= ctx_in->required_range_total)) {
    result.all_succeeded = false;
    return result;
  }

#ifdef _WIN32
  FileHandle fd = file_download_open_owned(dest_path, identity);
#else
  FileHandle fd = file_open_rw(dest_path);
#endif
  if (fd == INVALID_FILE_HANDLE) {
    result.all_succeeded = false;
    result.output_error = true;
    return result;
  }
#ifdef _WIN32
  uint64_t length;
  if (ctx_in && ctx_in->required_range_total &&
      (!file_download_handle_size(fd, &length) ||
       length != (compact ? ranges[0].end - ranges[0].start + 1
                          : ctx_in->required_range_total))) {
    file_close(fd);
    result.all_succeeded = false;
    result.output_error = true;
    return result;
  }
#endif

  WorkerContext *contexts = calloc((size_t)n_workers, sizeof(WorkerContext));
  dm_thread_t *threads = calloc((size_t)n_workers, sizeof(dm_thread_t));
  bool *thread_started = calloc((size_t)n_workers, sizeof(bool));
  if (!contexts || !threads || !thread_started) {
    file_close(fd);
    free(contexts);
    free(threads);
    free(thread_started);
    result.all_succeeded = false;
    return result;
  }

  uint64_t per_worker_limit = 0;
  if (total_speed_limit_bps > 0) {
    per_worker_limit = total_speed_limit_bps / (uint64_t)n_workers;
    if (per_worker_limit == 0)
      per_worker_limit = 1;
  }

  for (int i = 0; i < n_workers; i++) {
    contexts[i].url = url;
    contexts[i].range = ranges[i];
    contexts[i].fd = fd;
    contexts[i].download_bytes_done = total_bytes_downloaded;
    contexts[i].cancel_flag = cancel_flag;
    contexts[i].pause_flag = pause_flag;
    contexts[i].chunk_progress_slot =
        chunk_progress_slots ? chunk_progress_slots[i] : NULL;
    contexts[i].total_workers = n_workers;
    contexts[i].speed_limit_bps = per_worker_limit;
    contexts[i].request_ctx = ctx_in;
    contexts[i].asset = asset;
    contexts[i].pool = rebalance;
    contexts[i].slot_index = i;
    contexts[i].download_id = download_id;
    if (dm_thread_create(&threads[i], worker_thread_function, &contexts[i]) !=
        0) {
      LOG_ERROR("failed to create worker thread %d", i);
      if (cancel_flag)
        atomic_store(cancel_flag, true);
      result.all_succeeded = false;
      break;
    }
    thread_started[i] = true;
  }

  for (int i = 0; i < n_workers; i++) {
    if (!thread_started[i])
      continue;
    int thread_result;
    dm_thread_join(&threads[i], &thread_result);
    if (!contexts[i].succeeded) {
      result.all_succeeded = false;
    }
    if (contexts[i].range_invalidated)
      result.range_invalidated = true;
    result.range_rejected |= contexts[i].range_rejected;
    result.output_error |= contexts[i].output_error;
    result.disk_full |= contexts[i].disk_full;
    if (i < MAX_WORKERS) {
      result.chunk_succeeded[i] = contexts[i].succeeded;
    }
  }

  /* Total bytes rely on the global atomic counter (already updated by
     every worker via download_bytes_done). */
  result.total_bytes_downloaded =
      total_bytes_downloaded ? atomic_load(total_bytes_downloaded) : 0;

#ifdef _WIN32
  if (!file_download_flush(fd)) {
    result.all_succeeded = false;
    result.checkpoint_failed = true;
    result.output_error = true;
    result.disk_full |= file_download_disk_full();
  }
#endif
  file_close(fd);
  free(contexts);
  free(threads);
  free(thread_started);
  return result;
}

WorkerPoolResult worker_pool_run(
    const char *url, const Range *ranges, int n_workers, const char *dest_path,
#ifdef _WIN32
    const FileIdentity *identity,
#endif
    _Atomic uint64_t *total_bytes_downloaded, _Atomic bool *cancel_flag,
    _Atomic bool *pause_flag, _Atomic uint64_t **chunk_progress_slots,
    uint64_t total_speed_limit_bps, const RequestContext *ctx_in,
    RebalancePool *rebalance, uint32_t download_id) {
  return run_pool(url, ranges, n_workers, dest_path,
#ifdef _WIN32
                  identity,
#endif
                  total_bytes_downloaded, cancel_flag, pause_flag, chunk_progress_slots,
                  total_speed_limit_bps, ctx_in, rebalance, download_id, NULL);
}

bool worker_pool_fetch_asset(const char *url, Range range, const char *dest_path,
#ifdef _WIN32
                             const FileIdentity *identity,
#endif
                             _Atomic uint64_t *downloaded, _Atomic bool *cancel,
                             _Atomic bool *pause, _Atomic uint64_t *progress,
                             const RequestContext *request,
                             WorkerAsset *asset, uint32_t download_id) {
  return run_pool(url, &range, 1, dest_path,
#ifdef _WIN32
                  identity,
#endif
                  downloaded, cancel, pause, &progress, 0, request,
                  NULL, download_id, asset).all_succeeded;
}
