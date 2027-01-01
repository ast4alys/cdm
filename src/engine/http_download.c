// SPDX-License-Identifier: MIT
#include "http_download.h"
#include "engine_runner.h"
#include "http_fairness.h"

#include "../persistence/db.h"
#include "../platform/bandwidth.h"
#include "../platform/thread.h"
#include "../platform/sha256.h"
#include "../utils/log.h"
#include "../utils/redact.h"
#include "../utils/url.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#ifdef _WIN32
#define strncasecmp _strnicmp
#define strcasecmp _stricmp
#else
#include <strings.h>
#endif

enum {
  CHECKPOINT_MS = 1000, POLL_MS = 25, RAMP_INTERVAL_MS = 250,
  SPLIT_RAMP_MS = 100, GOOGLE_RAMP_MS = 2000, GOOGLE_MAX_STREAMS = 4,
  GOOGLE_SECONDARY_IDLE_MS = 4000, GOOGLE_HEALTHY_IDLE_MS = 1000,
  GOOGLE_STALL_MS = 20000, GOOGLE_HEADERS_MS = 45000,
  FAIR_STARTUP_MS = 750, OVERLAP_LOG_MS = 1500, MAX_RETRIES = 3
};

typedef enum { PROBE, WHOLE, BOUNDED } RequestKind;
typedef enum { RESTART_NONE, RESTART_PROBE, RESTART_WHOLE } Restart;

typedef struct {
  unsigned attempts, failures;
  int64_t last_network_progress;
  bool reassigned_after_idle;
} WorkHistory;

typedef struct {
  ByteInterval range;
  WorkHistory history;
} Work;

typedef struct {
  ByteInterval remaining;
  uint64_t start;
  uint64_t written;
  uint64_t speed_bps, sample_bytes;
  int64_t idle_since, sample_at;
  WorkHistory history;
  bool active, shortened, interrupted, writing, response_ready;
} Segment;

typedef struct {
  DbMirror row;
  char origin[DB_HTTP_FINGERPRINT_SIZE], effective[DB_HTTP_FINGERPRINT_SIZE];
  char etag[sizeof(((FileInfo *)0)->etag)];
  char last_modified[sizeof(((FileInfo *)0)->last_modified)];
  unsigned failures;
  bool disabled, validated, pinned;
} Mirror;

typedef struct {
  Mirror *mirrors;
  size_t mirror_count, next_source;
  bool primary_disabled, discard_mirrors, scoped_redirects;
  Download *download;
  const RequestContext *request;
  HttpPrepareOutput prepare;
  DownloadManagerConfig config;
  dm_mutex_t lock, tls_lock;
  CURLSH *tls_sessions;
  FileHandle file;
  FileInfo info;
  char validator[256];
  char fingerprint[DB_HTTP_FINGERPRINT_SIZE];
  char origin[DB_HTTP_FINGERPRINT_SIZE], effective_origin[DB_HTTP_FINGERPRINT_SIZE];
  Work *pending;
  size_t pending_count, pending_capacity;
  ByteInterval *complete;
  size_t complete_count, complete_capacity;
  Segment segments[MAX_WORKERS];
  _Atomic bool interrupt_transfer[MAX_WORKERS];
  HttpFairJob fair;
  int64_t rate_sample_at, last_split_at;
  uint64_t rate_sample_bytes, sampled_rate, request_latency_ms;
  unsigned active, limit, ceiling;
  unsigned peak_streams, requests;
  uint64_t new_connections;
  int error;
  Restart restart;
  int64_t retry_at, ramp_at;
  unsigned rate_failures;
  uint64_t recovery_bytes;
  bool recovering;
  uint64_t write_epoch, saved_epoch;
  bool ready, resumable, parallel, probe_claimed;
  bool effective_context;
  RequestKind starting_request;
  char failure[256];
} DownloadJob;

typedef struct {
  DownloadJob *job;
  unsigned index;
  Mirror *mirror;
  HttpOriginLease lease;
  bool checking, deferred;
  CURL *easy;
  CURLM *multi;
#ifdef _WIN32
  HANDLE write_event;
#endif
  int64_t request_at;
  bool send_context;
  RequestKind kind;
  Work work;
  FileInfo response;
  ByteInterval content_range;
  uint64_t range_total, content_length;
  long status;
  bool saw_range, valid_range, saw_length, saw_etag, saw_last_modified, saw_date;
  bool advertised_ranges;
  bool accept_body, unknown_size, unexpected_html;
  bool incompatible_encoding, headers_complete, boundary_abort;
  bool validator_changed, malformed, intentional_interrupt;
  char retry_after[96];
  char response_date[128];
} HttpWorker;

typedef struct OriginCooldown {
  char key[DB_HTTP_FINGERPRINT_SIZE];
  int64_t until;
  struct OriginCooldown *next;
} OriginCooldown;

static once_flag origin_once = ONCE_FLAG_INIT;
static dm_mutex_t origin_lock;
static bool origin_lock_ready;
static OriginCooldown *origin_cooldowns;
static _Atomic bool origin_cooldowns_present;

static void init_origin_lock(void) {
  origin_lock_ready = dm_mutex_init(&origin_lock) == 0;
}

static void fingerprint_url(const char *url, char out[DB_HTTP_FINGERPRINT_SIZE]);

static void origin_key(const char *url, char out[DB_HTTP_FINGERPRINT_SIZE]) {
  char normalized[2048];
  out[0] = '\0';
  if (!url_normalize(url, normalized, sizeof(normalized)))
    return;
  char *authority = strstr(normalized, "://") + 3;
  char *end = authority + strcspn(authority, "/?#");
  char *host = authority;
  for (char *cursor = authority; cursor < end; cursor++)
    if (*cursor == '@')
      host = cursor + 1;
  memmove(authority, host, (size_t)(end - host));
  authority[end - host] = '\0';
  fingerprint_url(normalized, out);
}

static bool googleusercontent_url(const char *url) {
  CURLU *parsed = curl_url();
  char *host = NULL;
  bool matches = false;
  if (parsed && curl_url_set(parsed, CURLUPART_URL, url, 0) == CURLUE_OK &&
      curl_url_get(parsed, CURLUPART_HOST, &host, 0) == CURLUE_OK) {
    static const char suffix[] = ".googleusercontent.com";
    size_t length = strlen(host);
    if (length && host[length - 1] == '.')
      host[--length] = '\0';
    matches = strcasecmp(host, "drive.usercontent.google.com") == 0 ||
              (length >= sizeof(suffix) &&
               strcasecmp(host + length - (sizeof(suffix) - 1), suffix) == 0);
  }
  curl_free(host);
  if (parsed)
    curl_url_cleanup(parsed);
  return matches;
}

static unsigned stream_ceiling(const DownloadJob *job, uint64_t total) {
  unsigned limit = job->download->http_stream_limit;
  if (job->download->http_googleusercontent && (!limit || limit > GOOGLE_MAX_STREAMS))
    limit = GOOGLE_MAX_STREAMS;
  unsigned configured = (unsigned)job->config.max_connections_per_download;
  return (unsigned)choose_worker_count(total, (int)(limit && limit < configured
                                                       ? limit : configured));
}

/* The registry survives individual downloads. Prune expired entries on use.
 * No registry operation acquires a download's mutex. */
static int64_t shared_cooldown(const char *primary, const char *secondary,
                               int64_t now, int64_t update_until) {
  if (update_until <= now && !atomic_load(&origin_cooldowns_present))
    return 0;
  call_once(&origin_once, init_origin_lock);
  if (!origin_lock_ready)
    return 0;
  dm_mutex_lock(&origin_lock);
  int64_t deadline = 0;
  bool has_primary = false;
  OriginCooldown **link = &origin_cooldowns;
  while (*link) {
    OriginCooldown *entry = *link;
    if (entry->until <= now) {
      *link = entry->next;
      free(entry);
      continue;
    }
    if (strcmp(entry->key, primary) == 0) {
      has_primary = true;
      if (update_until > entry->until)
        entry->until = update_until;
    }
    if ((strcmp(entry->key, primary) == 0 ||
         (secondary && strcmp(entry->key, secondary) == 0)) &&
        entry->until > deadline)
      deadline = entry->until;
    link = &entry->next;
  }
  if (!has_primary && primary[0] && update_until > now) {
    OriginCooldown *entry = malloc(sizeof(*entry));
    if (entry) {
      snprintf(entry->key, sizeof(entry->key), "%s", primary);
      entry->until = update_until;
      entry->next = origin_cooldowns;
      origin_cooldowns = entry;
    }
  }
  atomic_store(&origin_cooldowns_present, origin_cooldowns != NULL);
  dm_mutex_unlock(&origin_lock);
  return deadline;
}

static bool stopped(const DownloadJob *job) {
  return atomic_load(&job->download->cancel_requested) ||
         atomic_load(&job->download->pause_requested);
}

const char *http_download_validator(const char *etag, const char *last_modified,
                                    bool strong_last_modified) {
  size_t length = strlen(etag);
  if (length >= 2 && etag[0] == '"' && etag[length - 1] == '"') {
    bool valid = true;
    for (size_t i = 1; i < length - 1; i++) {
      unsigned char byte = (unsigned char)etag[i];
      if (byte <= ' ' || byte == '"' || byte == 127)
        valid = false;
    }
    if (valid)
      return etag;
  }
  return !etag[0] && strong_last_modified && last_modified[0] &&
                 !strpbrk(last_modified, "\r\n") &&
                 curl_getdate(last_modified, NULL) >= 0
             ? last_modified : "";
}

static bool grow_array(void **array, size_t *capacity, size_t used, size_t width) {
  if (used < *capacity)
    return true;
  size_t next = *capacity ? *capacity * 2 : 16;
  if (next <= *capacity || next > SIZE_MAX / width)
    return false;
  void *grown = realloc(*array, next * width);
  if (!grown)
    return false;
  *array = grown;
  *capacity = next;
  return true;
}

static bool push_work(DownloadJob *job, Work work) {
  void *array = job->pending;
  if (!grow_array(&array, &job->pending_capacity, job->pending_count, sizeof(Work)))
    return false;
  job->pending = array;
  job->pending[job->pending_count++] = work;
  return true;
}

static bool record_interval(DownloadJob *job, ByteInterval interval) {
  if (interval.start == interval.end)
    return true;
  void *array = job->complete;
  if (!grow_array(&array, &job->complete_capacity, job->complete_count,
                  sizeof(ByteInterval)))
    return false;
  job->complete = array;
  job->complete[job->complete_count++] = interval;
  return true;
}

static bool seed_resume(DownloadJob *job) {
  uint64_t next = job->info.total_size, received = 0;
  for (size_t i = job->complete_count; i > 0; i--) {
    ByteInterval interval = job->complete[i - 1];
    if (interval.end < next && !push_work(job, (Work){.range = {interval.end, next}}))
      return false;
    next = interval.start;
    received += interval.end - interval.start;
  }
  if (next && !push_work(job, (Work){.range = {0, next}}))
    return false;
  atomic_store(&job->download->bytes_downloaded, received);
  return true;
}

static int64_t stall_timeout_ms(const DownloadJob *job) {
  int64_t configured = (int64_t)job->config.transfer_timeout_sec * 1000;
  return job->download->http_googleusercontent && configured < GOOGLE_STALL_MS
             ? GOOGLE_STALL_MS : configured;
}

/* Keep one stream while it fills a configured budget. Allow a second stream
 * after a sample shows headroom, then measure again before adding another. */
static bool split_fits_budget(DownloadJob *job, uint64_t cap, int64_t now) {
  if (!cap)
    return true;
  const int64_t sample_ms = 250;
  int64_t elapsed = now - job->rate_sample_at;
  if (elapsed >= sample_ms) {
    uint64_t received = atomic_load(&job->download->bytes_downloaded);
    job->sampled_rate = (uint64_t)((long double)(received - job->rate_sample_bytes) *
                                   1000 / elapsed);
    job->rate_sample_at = now;
    job->rate_sample_bytes = received;
  }
  return now - job->last_split_at >= sample_ms &&
         job->sampled_rate < cap - cap / 5;
}

static void interrupt_slot(DownloadJob *job, unsigned index) {
  job->segments[index].interrupted = true;
  atomic_store(&job->interrupt_transfer[index], true);
}

/* Called with the job locked. Ownership moves before the old stream can issue
 * another write. For takeover, remaining.start is past any write in flight. */
static bool steal(HttpWorker *worker, Work *work, uint64_t cap, int64_t now) {
  DownloadJob *job = worker->job;
  Segment *largest = NULL, *stalled = NULL;
  unsigned stalled_slot = 0;
  int64_t timeout = stall_timeout_ms(job);
  uint64_t highest_score = 0;
  uint64_t request_ms = job->request_latency_ms > POLL_MS ? job->request_latency_ms : POLL_MS;
  for (unsigned i = 0; i < job->ceiling; i++) {
    Segment *candidate = &job->segments[i];
    if (!candidate->active || candidate->interrupted)
      continue;
    uint64_t remaining = candidate->remaining.end - candidate->remaining.start;
    if (!remaining)
      continue;
    if (candidate->response_ready && !candidate->writing &&
        now - candidate->idle_since >= timeout &&
        (!stalled || candidate->idle_since < stalled->idle_since)) {
      stalled = candidate;
      stalled_slot = i;
    }
    uint64_t score = segmenter_split_score(remaining, candidate->speed_bps, request_ms);
    if (score > highest_score) {
      largest = candidate;
      highest_score = score;
    }
  }
  if (stalled) {
    if (stalled->history.failures >= MAX_RETRIES) {
      job->error = -1;
      return false;
    }
    *work = (Work){stalled->remaining, stalled->history};
    work->history.failures++;
    stalled->remaining.end = stalled->remaining.start;
    stalled->shortened = true;
    interrupt_slot(job, stalled_slot);
    return true;
  }
  if (!largest || !split_fits_budget(job, cap, now) ||
      !segmenter_split(&largest->remaining, &work->range))
    return false;
  job->last_split_at = now;
  work->history = largest->history;
  largest->shortened = true;
  return true;
}

typedef enum { NO_MORE, WAIT, CLAIMED } Claim;

static uint64_t effective_speed_cap(const DownloadJob *job) {
  uint64_t cap = config_get_max_speed_bytes_per_sec();
  uint64_t limit = atomic_load(&job->download->speed_limit);
  if (limit && (!cap || limit < cap))
    cap = limit;
  return cap;
}

/* Admit one trial at a time. A connection waiting for headers must not
 * cause a burst of additional connections to the same origin. */
static bool can_ramp(const DownloadJob *job, int64_t now) {
  for (unsigned i = 0; i < job->ceiling; i++) {
    const Segment *segment = &job->segments[i];
    if (!segment->active || segment->interrupted)
      continue;
    if (!segment->response_ready)
      return false;
    if (job->download->http_googleusercontent &&
        (segment->written - segment->start < 256 * 1024 ||
         now - segment->idle_since > GOOGLE_RAMP_MS))
      return false;
  }
  return true;
}

/* The primary establishes the representation. Rotate ties across origins
 * after that, preferring the least occupied origin across all running jobs. */
static bool choose_source(DownloadJob *job, int64_t now, size_t *selected) {
  size_t sources = job->ready && job->resumable ? job->mirror_count + 1 : 1;
  unsigned best = UINT_MAX;
  bool available = false;
  for (size_t i = 0; i < sources; ++i) {
    size_t index = (job->next_source + i) % sources;
    Mirror *mirror = index ? &job->mirrors[index - 1] : NULL;
    if (mirror ? mirror->disabled : job->primary_disabled)
      continue;
    const char *origin = mirror ? mirror->origin : job->origin;
    const char *effective = mirror ? mirror->effective : job->effective_origin;
    if (shared_cooldown(origin, effective, now, 0) > now)
      continue;
    unsigned load = sources > 1 ? http_origin_load(*effective ? effective : origin) : 0;
    if (load < best) {
      *selected = index;
      best = load;
      available = true;
    }
  }
  return available;
}

static Claim claim_work(HttpWorker *worker) {
  DownloadJob *job = worker->job;
  int64_t now = dm_monotonic_ms();
  uint64_t cap = effective_speed_cap(job);
  dm_mutex_lock(&job->lock);
  Claim result = WAIT;
  int64_t shared = shared_cooldown(job->origin, job->effective_origin, now, 0);
  if (shared > now && !job->ready)
    job->recovering = true;
  if (job->error || job->restart || stopped(job) ||
      (job->ready && job->active == 0 && !job->pending_count)) {
    result = NO_MORE;
  } else if (now >= job->retry_at && (now >= shared || (job->mirror_count && job->ready))) {
    if (job->ready && !job->recovering && job->limit < job->ceiling &&
        (!job->download->http_stream_limit || job->limit < job->download->http_stream_limit) &&
        job->active >= job->limit && now >= job->ramp_at && can_ramp(job, now)) {
      job->limit++;
      job->ramp_at = now + (job->download->http_googleusercontent ? GOOGLE_RAMP_MS : SPLIT_RAMP_MS);
    }
    if (job->ready && job->recovering && job->limit == 1 && job->ceiling > 1 &&
        job->download->http_stream_limit != 1 &&
        now >= job->ramp_at && can_ramp(job, now) &&
        atomic_load(&job->download->bytes_downloaded) >= job->recovery_bytes + 256 * 1024) {
      job->limit = 2;
      job->ramp_at = now +
                    (job->download->http_googleusercontent ? GOOGLE_RAMP_MS : RAMP_INTERVAL_MS);
    }
    bool probe = !job->ready && !job->probe_claimed && worker->index == 0;
    bool pending = job->ready && job->pending_count;
    bool splitting = job->ready && !pending && job->parallel;
    size_t source = 0;
    if (job->active < job->limit && (probe || pending || splitting) &&
        choose_source(job, now, &source) &&
        http_fairness_acquire(&job->fair, splitting)) {
      if (probe) {
        job->probe_claimed = true;
        worker->kind = job->starting_request;
        result = CLAIMED;
      } else if (pending) {
        worker->kind = BOUNDED;
        worker->work = job->pending[--job->pending_count];
        result = CLAIMED;
      } else if (steal(worker, &worker->work, cap, now)) {
        worker->kind = BOUNDED;
        result = CLAIMED;
      } else {
        http_fairness_release(&job->fair);
      }
      if (result == CLAIMED) {
        worker->mirror = source ? &job->mirrors[source - 1] : NULL;
        worker->checking = worker->mirror && !worker->mirror->validated;
        job->next_source = source + 1;
        http_origin_enter(&worker->lease, worker->mirror ? worker->mirror->origin : job->origin);
      }
    }
  }
  if (result == CLAIMED) {
    ByteInterval range = worker->kind == BOUNDED ? worker->work.range : (ByteInterval){0};
    job->segments[worker->index] = (Segment){
        .remaining = range, .start = range.start, .written = range.start,
        .idle_since = now, .history = worker->work.history, .active = true};
    job->segments[worker->index].history.attempts++;
    atomic_store(&job->interrupt_transfer[worker->index], false);
    job->active++;
    if (job->active > job->peak_streams)
      job->peak_streams = job->active;
  }
  dm_mutex_unlock(&job->lock);
  return result;
}

static bool read_uint(const char **cursor, uint64_t *number) {
  const char *p = *cursor;
  if (*p < '0' || *p > '9')
    return false;
  uint64_t value = 0;
  do {
    unsigned digit = (unsigned)(*p++ - '0');
    if (value > ((uint64_t)INT64_MAX - digit) / 10)
      return false;
    value = value * 10 + digit;
  } while (*p >= '0' && *p <= '9');
  *cursor = p;
  *number = value;
  return true;
}

static bool read_content_range(const char *value, ByteInterval *range, uint64_t *total) {
  if (strncasecmp(value, "bytes ", 6) != 0)
    return false;
  const char *p = value + 6;
  if (!read_uint(&p, &range->start) || *p++ != '-' ||
      !read_uint(&p, &range->end) || *p++ != '/' ||
      !read_uint(&p, total) || *p || range->end < range->start || range->end >= *total)
    return false;
  range->end++;
  return true;
}

static bool header_value(char *out, size_t capacity, const char *data, size_t size,
                         const char *name) {
  size_t prefix = strlen(name);
  if (prefix > size || strncasecmp(data, name, prefix) != 0)
    return false;
  const char *first = data + prefix;
  const char *end = data + size;
  while (first < end && (*first == ' ' || *first == '\t'))
    first++;
  while (first < end && memchr(" \t\r\n", end[-1], 4))
    end--;
  size_t length = (size_t)(end - first);
  if (length >= capacity || memchr(first, '\0', length))
    length = 0;
  memcpy(out, first, length);
  out[length] = '\0';
  return true;
}

/* Entity tags are scoped to a URL. Keep a digest so redirects with embedded
 * credentials do not introduce another copy of those credentials in SQLite. */
static void fingerprint_url(const char *url, char out[DB_HTTP_FINGERPRINT_SIZE]) {
  SHA256_CTX context;
  uint8_t digest[SHA256_BLOCK_SIZE];
  sha256_init(&context);
  sha256_update(&context, (const uint8_t *)url, strlen(url));
  sha256_final(&context, digest);
  sha256_to_hex(digest, out);
}

static bool setup_initial_response(HttpWorker *worker) {
  DownloadJob *job = worker->job;
  FileInfo *info = &worker->response;
  if (worker->status == 206) {
    ByteInterval range = worker->content_range;
    if (worker->kind != PROBE || !worker->valid_range ||
        worker->incompatible_encoding || range.start ||
        range.end != worker->range_total ||
        (worker->saw_length && worker->content_length != range.end))
      return false;
    info->total_size = worker->range_total;
    info->supports_ranges = true;
  } else {
    info->supports_ranges = false;
    info->total_size = worker->content_length;
    worker->unknown_size = worker->status == 200 && !worker->saw_length;
  }

  char *final_url = NULL;
  if (curl_easy_getinfo(worker->easy, CURLINFO_EFFECTIVE_URL, &final_url) != CURLE_OK ||
      !final_url || strlen(final_url) >= sizeof(info->effective_url))
    return false;
  snprintf(info->effective_url, sizeof(info->effective_url), "%s", final_url);
  char fingerprint[DB_HTTP_FINGERPRINT_SIZE], origin[DB_HTTP_FINGERPRINT_SIZE] = {0};
  fingerprint_url(final_url, fingerprint);
  origin_key(final_url, origin);
  /* A minute of separation is conservative when the origin and an
   * intermediary might have supplied the two dates from different clocks. */
  if (!worker->saw_etag && worker->saw_last_modified && worker->saw_date) {
    time_t date = curl_getdate(worker->response_date, NULL);
    time_t modified = curl_getdate(info->last_modified, NULL);
    info->strong_last_modified = date >= 0 && modified >= 0 &&
                                 difftime(date, modified) >= 60.0;
  }
  const char *validator = http_download_validator(info->etag, info->last_modified,
                                                  info->strong_last_modified);
  bool digest_protected = job->mirror_count && job->request->trusted_sha256;
  bool resumable = info->supports_ranges && (validator[0] || digest_protected);
  bool googleusercontent = googleusercontent_url(final_url);

  FileHandle file = INVALID_FILE_HANDLE;
  int rc = job->prepare(job->download, info, &file);
  dm_mutex_lock(&job->lock);
  if (rc != 0) {
    job->error = rc;
    dm_mutex_unlock(&job->lock);
    return false;
  }
  job->file = file;
  job->info = *info;
  job->effective_context = worker->send_context;
  memcpy(job->fingerprint, fingerprint, sizeof(job->fingerprint));
  memcpy(job->effective_origin, origin, sizeof(job->effective_origin));
  snprintf(job->validator, sizeof(job->validator), "%s", validator);
  job->download->http_googleusercontent |= googleusercontent;
  job->resumable = resumable;
  unsigned limit = resumable ? stream_ceiling(job, info->total_size) : 1;
  job->ceiling = limit;
  job->limit = 1;
  job->ramp_at = dm_monotonic_ms() +
                 (job->download->http_googleusercontent ? GOOGLE_RAMP_MS :
                  job->recovering ? RAMP_INTERVAL_MS : 0);
  job->parallel = limit > 1;
  job->segments[worker->index].remaining.end =
      worker->unknown_size ? INT64_MAX : info->total_size;
  job->ready = true;
  job->rate_sample_at = job->last_split_at = dm_monotonic_ms();
  job->rate_sample_bytes = atomic_load(&job->download->bytes_downloaded);
  job->sampled_rate = 0;
  dm_mutex_unlock(&job->lock);
  return true;
}

static bool validate_bounded(HttpWorker *worker) {
  DownloadJob *job = worker->job;
  if (worker->status == 200 || worker->status == 416) {
    /* A job opened from a checkpoint first tries the new representation from
     * byte zero. An origin that rejected a range after the probe goes whole. */
    if (worker->mirror || job->info.effective_url[0])
      worker->malformed = true;
    else
      worker->validator_changed = true;
    return false;
  }
  if (worker->status != 206)
    return false;
  if (worker->mirror && job->request->trusted_sha256) {
    /* Origins assign their own validators. The digest verifies the assembled
     * file, while each mirror's probe pins its validators for this transfer. */
    Mirror *mirror = worker->mirror;
    dm_mutex_lock(&job->lock);
    bool changed = mirror->pinned &&
        (strcmp(worker->response.etag, mirror->etag) != 0 ||
         strcmp(worker->response.last_modified, mirror->last_modified) != 0);
    dm_mutex_unlock(&job->lock);
    if (changed) {
      worker->validator_changed = true;
      return false;
    }
  } else {
    bool use_etag = job->validator[0] == '"';
    const char *received = use_etag ? worker->response.etag : worker->response.last_modified;
    bool present = use_etag ? worker->saw_etag : worker->saw_last_modified;
    /* Cross-origin validator matching is an operator-trusted assertion. */
    if (worker->mirror && !use_etag) {
      time_t date = curl_getdate(worker->response_date, NULL);
      time_t modified = curl_getdate(received, NULL);
      if (worker->saw_etag || date < 0 || modified < 0 || difftime(date, modified) < 60) {
        worker->validator_changed = true;
        return false;
      }
    }
    bool required = job->download->verified_address || worker->mirror;
    if ((required && !present) ||
        (job->validator[0] && present && strcmp(received, job->validator) != 0)) {
      worker->validator_changed = true;
      return false;
    }
  }
  if (!worker->mirror) {
    char *effective = NULL;
    char fingerprint[DB_HTTP_FINGERPRINT_SIZE];
    if (curl_easy_getinfo(worker->easy, CURLINFO_EFFECTIVE_URL, &effective) != CURLE_OK ||
        !effective)
      return false;
    fingerprint_url(effective, fingerprint);
    if (strcmp(fingerprint, job->fingerprint) != 0) {
      worker->validator_changed = true;
      return false;
    }
  }
  ByteInterval expected = worker->checking ? (ByteInterval){0, 1} : worker->work.range;
  if (!worker->valid_range || worker->incompatible_encoding ||
      worker->range_total != job->info.total_size ||
      worker->content_range.start != expected.start ||
      worker->content_range.end != expected.end ||
      (worker->saw_length && worker->content_length != expected.end - expected.start)) {
    worker->malformed = true;
    return false;
  }
  return true;
}

static void finish_headers(HttpWorker *worker) {
  if (worker->status == 200 || worker->status == 206) {
    DownloadJob *job = worker->job;
    int64_t elapsed = dm_monotonic_ms() - worker->request_at;
    dm_mutex_lock(&job->lock);
    if (elapsed > 0)
      job->request_latency_ms = job->request_latency_ms
          ? (3 * job->request_latency_ms + (uint64_t)elapsed) / 4
          : (uint64_t)elapsed;
    dm_mutex_unlock(&job->lock);
  }
  if (worker->status == 407 || worker->status == 429 || worker->status == 503)
    return;
  if (worker->response.html_response) {
    char *effective = NULL;
    curl_easy_getinfo(worker->easy, CURLINFO_EFFECTIVE_URL, &effective);
    const char *name = worker->job->download->dest_path;
    const char *ext = strrchr(name, '.');
    bool html_file = ext && (!strcasecmp(ext, ".html") || !strcasecmp(ext, ".htm"));
    worker->unexpected_html = !html_file && (worker->kind == BOUNDED ||
        worker->job->download->verified_address ||
        (effective && strcmp(effective, worker->job->download->url)));
    if (worker->unexpected_html)
      return;
  }
  if (worker->kind == BOUNDED) {
    worker->accept_body = validate_bounded(worker);
  } else if (worker->status == 200 || worker->status == 206 || worker->status == 204) {
    worker->accept_body = setup_initial_response(worker);
    worker->malformed = !worker->accept_body;
  } else if (worker->status == 416 && worker->kind == PROBE) {
    worker->malformed = true;
  }
}

static size_t receive_header(char *data, size_t size, size_t count, void *context) {
  HttpWorker *worker = context;
  size_t bytes = size * count;
  char value[128];
  if (bytes >= 5 && strncasecmp(data, "HTTP/", 5) == 0) {
    worker->unexpected_html = false;
    worker->response = (FileInfo){0};
    worker->accept_body = worker->headers_complete = false;
    worker->saw_range = worker->valid_range = worker->saw_length = false;
    worker->advertised_ranges = false;
    worker->saw_etag = worker->saw_last_modified = worker->saw_date = false;
    worker->response_date[0] = '\0';
    worker->incompatible_encoding = false;
    worker->content_length = 0;
    worker->retry_after[0] = '\0';
    worker->status = 0;
    const char *space = memchr(data, ' ', bytes);
    if (space && (size_t)(data + bytes - space) >= 4 &&
        space[1] >= '1' && space[1] <= '5' &&
        space[2] >= '0' && space[2] <= '9' && space[3] >= '0' && space[3] <= '9')
      worker->status = (space[1] - '0') * 100 + (space[2] - '0') * 10 + (space[3] - '0');
  } else if (!worker->headers_complete) {
    if (bytes == 2 && data[0] == '\r' && data[1] == '\n') {
      worker->headers_complete = true;
      finish_headers(worker);
      if (worker->accept_body && !worker->checking) {
        DownloadJob *job = worker->job;
        dm_mutex_lock(&job->lock);
        Segment *segment = &job->segments[worker->index];
        segment->response_ready = true;
        segment->idle_since = dm_monotonic_ms();
        dm_mutex_unlock(&job->lock);
      }
      if (worker->malformed || worker->validator_changed ||
          ((worker->status == 429 || worker->status == 503) &&
           (!worker->saw_length || worker->content_length != 0)))
        return 0;
    } else if (header_value(value, sizeof(value), data, bytes, "Content-Range:")) {
      worker->valid_range = !worker->saw_range &&
          read_content_range(value, &worker->content_range, &worker->range_total);
      worker->saw_range = true;
    } else if (header_value(value, sizeof(value), data, bytes, "Content-Length:")) {
      const char *cursor = value;
      uint64_t length;
      if (!read_uint(&cursor, &length) || *cursor ||
          (worker->saw_length && length != worker->content_length)) {
        worker->malformed = true;
        return 0;
      }
      worker->saw_length = true;
      worker->content_length = length;
    } else if (header_value(value, sizeof(value), data, bytes, "Accept-Ranges:")) {
      worker->advertised_ranges = strcasecmp(value, "bytes") == 0;
    } else if (header_value(worker->response.content_type, sizeof(worker->response.content_type), data, bytes, "Content-Type:")) {
      worker->response.html_response = strncasecmp(worker->response.content_type, "text/html", 9) == 0;
    } else if (header_value(value, sizeof(value), data, bytes, "Content-Encoding:")) {
      worker->incompatible_encoding |= strcasecmp(value, "identity") != 0;
    } else if (header_value(worker->response.etag, sizeof(worker->response.etag),
                            data, bytes, "ETag:")) {
      if (worker->saw_etag)
        worker->response.etag[0] = '\0';
      worker->saw_etag = true;
    } else if (header_value(worker->response.last_modified, sizeof(worker->response.last_modified),
                            data, bytes, "Last-Modified:")) {
      if (worker->saw_last_modified)
        worker->response.last_modified[0] = '\0';
      worker->saw_last_modified = true;
    } else if (header_value(worker->response_date, sizeof(worker->response_date),
                            data, bytes, "Date:")) {
      if (worker->saw_date)
        worker->response_date[0] = '\0';
      worker->saw_date = true;
    } else if (!header_value(worker->response.content_disposition,
                             sizeof(worker->response.content_disposition),
                             data, bytes, "Content-Disposition:")) {
      header_value(worker->retry_after, sizeof(worker->retry_after), data, bytes,
                   "Retry-After:");
    }
  }
  return bytes;
}

static size_t receive_body(char *data, size_t size, size_t count, void *context) {
  HttpWorker *worker = context;
  DownloadJob *job = worker->job;
  if ((size && count > SIZE_MAX / size) || stopped(job))
    return 0;
  size_t bytes = size * count;
  if (!worker->accept_body)
    return (worker->status >= 300 && worker->status < 400) ||
           worker->status == 407 ? bytes : 0;
  if (worker->checking)
    return bytes;
  int64_t network_at = dm_monotonic_ms();
  Segment *segment = &job->segments[worker->index];
  uint64_t offset = 0;
  dm_mutex_lock(&job->lock);
  if (job->error || job->restart || segment->interrupted) {
    worker->intentional_interrupt = true;
    dm_mutex_unlock(&job->lock);
    return 0;
  }
  if ((uint64_t)bytes > segment->remaining.end - segment->remaining.start &&
      !segment->shortened) {
    worker->malformed = true;
    dm_mutex_unlock(&job->lock);
    return 0;
  }
  size_t writable = segmenter_reserve(&segment->remaining, bytes, &offset);
  worker->boundary_abort = writable < bytes;
  segment->writing = writable != 0;
  if (writable) {
    if (!segment->sample_at)
      segment->sample_at = network_at;
    segment->sample_bytes += writable;
    int64_t elapsed = network_at - segment->sample_at;
    if (elapsed >= 50) {
      uint64_t rate = segment->sample_bytes * 1000 / (uint64_t)elapsed;
      segment->speed_bps = segment->speed_bps ? segment->speed_bps / 2 + rate / 2 : rate;
      segment->sample_at = network_at;
      segment->sample_bytes = 0;
    }
    segment->history.last_network_progress = network_at;
  }
  dm_mutex_unlock(&job->lock);

  if (writable && !bandwidth_acquire_for_job(&job->download->bandwidth, &job->download->speed_limit,
                       &job->fair.soft_cap_bps, writable,
                       &job->download->cancel_requested, &job->download->pause_requested,
                       &job->interrupt_transfer[worker->index])) {
    dm_mutex_lock(&job->lock);
    /* The unsaved reservation travels with the retry, starting at written. */
    segment->writing = false;
    worker->intentional_interrupt = atomic_load(&job->interrupt_transfer[worker->index]);
    dm_mutex_unlock(&job->lock);
    return 0;
  }

  int write_result = 0;
  if (writable) {
#ifdef _WIN32
    if (!worker->write_event)
      worker->write_event = file_write_event_create();
    write_result = worker->write_event
                       ? file_pwrite_with_event(job->file, data, writable, offset,
                                               worker->write_event)
                       : -1;
#else
    write_result = file_pwrite(job->file, data, writable, offset);
#endif
  }
  if (write_result != 0) {
#ifdef _WIN32
    if (file_download_disk_full())
      queue_manager_set_site_error(job->download->id, "Insufficient disk space");
#else
    if (errno == ENOSPC)
      queue_manager_set_site_error(job->download->id, "Insufficient disk space");
#endif
    dm_mutex_lock(&job->lock);
    job->error = -1;
    dm_mutex_unlock(&job->lock);
    return 0;
  }

  if (writable) {
    int64_t now = dm_monotonic_ms();
    dm_mutex_lock(&job->lock);
    segment->writing = false;
    segment->idle_since = now;
    segment->written = offset + writable;
    job->write_epoch++;
    dm_mutex_unlock(&job->lock);
    atomic_fetch_add(&job->download->bytes_downloaded, writable);
  }
  return worker->boundary_abort ? 0 : writable;
}

static const char *worker_url(const HttpWorker *worker) {
  DownloadJob *job = worker->job;
  const RequestContext *request = job->request;
  if (worker->mirror)
    return worker->mirror->row.url;
  /* Let libcurl apply the original redirect credential scope. */
  if (worker->kind == BOUNDED && job->info.effective_url[0] &&
      (job->scoped_redirects ||
       (!request->auth_user && !request->auth_password && !request->negotiated_auth &&
        !request->cookie && !request->extra_headers)))
    return job->info.effective_url;
  return job->download->url;
}

static void strip_range_headers(struct curl_slist **list) {
  while (*list) {
    struct curl_slist *header = *list;
    size_t length = strcspn(header->data, " :;\t");
    if ((length == 5 && strncasecmp(header->data, "Range", length) == 0) ||
        (length == 8 && strncasecmp(header->data, "If-Range", length) == 0)) {
      *list = header->next;
      header->next = NULL;
      curl_slist_free_all(header);
    } else {
      list = &header->next;
    }
  }
}

/* Only TLS sessions are shared. Each worker owns its multi handle and live
 * connections. libcurl also locks the share handle during attach/detach. */
static void lock_session(CURL *easy, curl_lock_data data, curl_lock_access access,
                         void *context) {
  (void)easy;
  (void)access;
  DownloadJob *job = context;
  dm_mutex_lock(data == CURL_LOCK_DATA_SSL_SESSION ? &job->tls_lock : &job->lock);
}

static void unlock_session(CURL *easy, curl_lock_data data, void *context) {
  (void)easy;
  DownloadJob *job = context;
  dm_mutex_unlock(data == CURL_LOCK_DATA_SSL_SESSION ? &job->tls_lock : &job->lock);
}

static bool configure_request(HttpWorker *worker, const char *url,
                              bool send_context, struct curl_slist **headers) {
  DownloadJob *job = worker->job;
  CURL *curl = worker->easy;
  const RequestContext *request = job->request;
  curl_easy_reset(curl);
  if (curl_apply_proxy(curl, &job->config) != CURLE_OK ||
      curl_apply_origin_auth(curl, send_context ? request : NULL) != CURLE_OK)
    return false;
  const char *extra_headers = send_context ? request->extra_headers : NULL;
  *headers = curl_client_build_headers(extra_headers);
  if (extra_headers && extra_headers[0] && !*headers)
    return false;
  strip_range_headers(headers);
  char range[64];
  const char *requested_range = NULL;
  if (worker->kind == PROBE) {
    requested_range = "0-";
  } else if (worker->kind == BOUNDED) {
    snprintf(range, sizeof(range), "%llu-%llu",
             (unsigned long long)worker->work.range.start,
             (unsigned long long)(worker->work.range.end - 1));
    requested_range = worker->checking ? "0-0" : range;
  }
  if (worker->kind == BOUNDED && job->validator[0] &&
      !(worker->mirror && job->request->trusted_sha256)) {
    char condition[sizeof(job->validator) + sizeof("If-Range: ")];
    snprintf(condition, sizeof(condition), "If-Range: %s", job->validator);
    struct curl_slist *next = curl_slist_append(*headers, condition);
    if (!next)
      return false;
    *headers = next;
  }
#define SET(option, value) do { \
    if (curl_easy_setopt(curl, option, value) != CURLE_OK) return false; \
  } while (0)
  SET(CURLOPT_SHARE, job->tls_sessions);
  SET(CURLOPT_URL, url);
  SET(CURLOPT_RANGE, requested_range);
  SET(CURLOPT_HTTPHEADER, *headers);
  SET(CURLOPT_FOLLOWLOCATION, job->scoped_redirects ? 0L : 1L);
  SET(CURLOPT_MAXREDIRS, 10L);
#if LIBCURL_VERSION_NUM >= 0x075500
  SET(CURLOPT_PROTOCOLS_STR, "http,https");
  SET(CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
  SET(CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
  SET(CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
  SET(CURLOPT_HTTP_CONTENT_DECODING, 0L);
  if (curl_version_info(CURLVERSION_NOW)->features & CURL_VERSION_HTTP2)
    SET(CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
  SET(CURLOPT_TCP_KEEPALIVE, 1L);
  SET(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
  SET(CURLOPT_NOSIGNAL, 1L);
  long connect_timeout = job->config.connect_timeout_sec;
  if (googleusercontent_url(url) && connect_timeout < GOOGLE_HEADERS_MS / 1000)
    connect_timeout = GOOGLE_HEADERS_MS / 1000;
  SET(CURLOPT_CONNECTTIMEOUT, connect_timeout);
  SET(CURLOPT_COOKIE, send_context ? request->cookie : NULL);
  SET(CURLOPT_REFERER, send_context ? request->referrer : NULL);
  SET(CURLOPT_USERAGENT, send_context && request->user_agent
                          ? request->user_agent : job->config.user_agent);
  SET(CURLOPT_HEADERFUNCTION, receive_header);
  SET(CURLOPT_HEADERDATA, worker);
  SET(CURLOPT_WRITEFUNCTION, receive_body);
  SET(CURLOPT_WRITEDATA, worker);
#undef SET
  return true;
}

/* Requeue a quiet secondary once when the primary is still productive.
 * Keep the hard timeout as the retry limit for a persistently stalled range. */
static bool reassign_idle_secondary(HttpWorker *worker, int64_t now) {
  DownloadJob *job = worker->job;
  Segment *segment = &job->segments[worker->index];
  const Segment *primary = &job->segments[0];
  if (!job->download->http_googleusercontent || worker->index == 0 ||
      worker->kind != BOUNDED || !segment->response_ready ||
      segment->history.reassigned_after_idle || segment->written >= segment->remaining.end ||
      now - segment->idle_since < GOOGLE_SECONDARY_IDLE_MS ||
      !primary->active || primary->interrupted || primary->written == primary->start ||
      now - primary->idle_since > GOOGLE_HEALTHY_IDLE_MS)
    return false;
  segment->history.reassigned_after_idle = true;
  return true;
}

static CURLcode perform_request(HttpWorker *worker, const char *url,
                                bool send_context) {
  DownloadJob *job = worker->job;
  struct curl_slist *headers = NULL;
  CURLcode result = CURLE_FAILED_INIT;
  worker->request_at = dm_monotonic_ms();
  bool googleusercontent = googleusercontent_url(url);
  worker->send_context = send_context;
  worker->status = 0;
  worker->advertised_ranges = false;
  bool added = configure_request(worker, url, send_context, &headers) &&
               curl_multi_add_handle(worker->multi, worker->easy) == CURLM_OK;
  if (added) {
    for (;;) {
      dm_mutex_lock(&job->lock);
      Segment *segment = &job->segments[worker->index];
      int64_t now = dm_monotonic_ms();
      bool interrupt = segment->interrupted || job->restart || job->error ||
          (segment->shortened && segment->written == segment->remaining.end) ||
          reassign_idle_secondary(worker, now);
      int64_t idle_since = segment->response_ready ? segment->idle_since : worker->request_at;
      int64_t idle = now - idle_since;
      int64_t timeout = stall_timeout_ms(job);
      if (!segment->response_ready) {
        int64_t headers_timeout = (int64_t)job->config.connect_timeout_sec * 1000;
        if (googleusercontent && headers_timeout < GOOGLE_HEADERS_MS)
          headers_timeout = GOOGLE_HEADERS_MS;
        if (headers_timeout > timeout)
          timeout = headers_timeout;
      }
      dm_mutex_unlock(&job->lock);
      if (interrupt || stopped(job)) {
        result = CURLE_ABORTED_BY_CALLBACK;
        worker->intentional_interrupt = interrupt;
        break;
      }
      /* Give an idle worker a polling tick to take over a stalled transfer. */
      if (idle > timeout + 2 * POLL_MS) {
        result = CURLE_OPERATION_TIMEDOUT;
        break;
      }
      int running = 0;
      if (curl_multi_perform(worker->multi, &running) != CURLM_OK)
        break;
      if (!running) {
        int remaining;
        CURLMsg *message = curl_multi_info_read(worker->multi, &remaining);
        if (message && message->msg == CURLMSG_DONE)
          result = message->data.result;
        break;
      }
      int ready = 0;
#if LIBCURL_VERSION_NUM >= 0x074200
      if (curl_multi_poll(worker->multi, NULL, 0, POLL_MS, &ready) != CURLM_OK)
        break;
#else
      if (curl_multi_wait(worker->multi, NULL, 0, POLL_MS, &ready) != CURLM_OK)
        break;
      if (!ready)
        dm_thread_sleep_ms(POLL_MS);
#endif
    }
    if (result != CURLE_OK) {
      long connect_status = 0;
      if (curl_easy_getinfo(worker->easy, CURLINFO_HTTP_CONNECTCODE,
                            &connect_status) == CURLE_OK && connect_status == 407)
        worker->status = 407;
    }
    long protocol = 0, connects = 0;
    curl_easy_getinfo(worker->easy, CURLINFO_HTTP_VERSION, &protocol);
    curl_easy_getinfo(worker->easy, CURLINFO_NUM_CONNECTS, &connects);
    dm_mutex_lock(&job->lock);
    job->requests++;
    if (connects > 0)
      job->new_connections += (uint64_t)connects;
    dm_mutex_unlock(&job->lock);
    const char *version = protocol == CURL_HTTP_VERSION_2_0 ? "2" :
#if LIBCURL_VERSION_NUM >= 0x074200
                          protocol == CURL_HTTP_VERSION_3 ? "3" :
#endif
                          protocol == CURL_HTTP_VERSION_1_1 ? "1.1" :
                          protocol == CURL_HTTP_VERSION_1_0 ? "1.0" : "unknown";
    LOG_DEBUG("HTTP worker=%u status=%ld protocol=%s new_connections=%ld accept_ranges_bytes=%s range=%s",
              worker->index, worker->status, version, connects,
              worker->advertised_ranges ? "yes" : "no",
              worker->kind == PROBE ? "open" : worker->kind == BOUNDED ? "bounded" : "none");
    curl_multi_remove_handle(worker->multi, worker->easy);
  }
  curl_slist_free_all(headers);
  return result;
}

static CURLcode run_request(HttpWorker *worker) {
  DownloadJob *job = worker->job;
  const char *url = worker_url(worker);
  bool cached_redirect = !worker->mirror && job->scoped_redirects &&
                         strcmp(url, job->download->url) != 0;
  bool send_context = worker->kind != BOUNDED || !job->info.effective_url[0] ||
                      !job->scoped_redirects || job->effective_context;
  if (worker->mirror)
    send_context = strcmp(worker->mirror->origin, job->origin) == 0;
  char next_url[IPC_MAX_URL_LEN];
  for (unsigned redirects = 0;; redirects++) {
    CURLcode result = perform_request(worker, url, send_context);
    if (cached_redirect && (worker->status == 401 || worker->status == 403 ||
                            worker->status == 404 || worker->status == 410)) {
      /* A signed redirect target may expire during the download. */
      cached_redirect = false;
      url = job->download->url;
      send_context = true;
      result = perform_request(worker, url, send_context);
    }
    cached_redirect = false;
    if (result != CURLE_OK || !job->scoped_redirects ||
        worker->status < 300 || worker->status >= 400)
      return result;

    char *target = NULL;
    if (curl_easy_getinfo(worker->easy, CURLINFO_REDIRECT_URL, &target) != CURLE_OK ||
        !target)
      return result;
    if (redirects == 10)
      return CURLE_TOO_MANY_REDIRECTS;

    CURLU *parsed = curl_url();
    if (!parsed)
      return CURLE_OUT_OF_MEMORY;
    char *resolved = NULL;
    if (curl_url_set(parsed, CURLUPART_URL, target, CURLU_DISALLOW_USER) == CURLUE_OK)
      curl_url_get(parsed, CURLUPART_URL, &resolved, 0);
    curl_url_cleanup(parsed);
    char target_origin[DB_HTTP_FINGERPRINT_SIZE];
    origin_key(resolved, target_origin);
    if (!target_origin[0] || strlen(resolved) >= sizeof(next_url)) {
      curl_free(resolved);
      return CURLE_URL_MALFORMAT;
    }

    /* Once the chain leaves the approved origin, keep the rest public. */
    send_context = send_context && strcmp(target_origin, job->origin) == 0;
    if (worker->mirror) {
      dm_mutex_lock(&job->lock);
      memcpy(worker->mirror->effective, target_origin, sizeof(target_origin));
      dm_mutex_unlock(&job->lock);
      int64_t now = dm_monotonic_ms();
      if (shared_cooldown(target_origin, NULL, now, 0) > now) {
        worker->deferred = true;
        curl_free(resolved);
        return CURLE_AGAIN;
      }
    }
    http_origin_enter(&worker->lease, target_origin);
    strcpy(next_url, resolved);
    curl_free(resolved);
    url = next_url;
  }
}

static uint64_t retry_seconds(const char *value, unsigned failures) {
  uint64_t seconds;
  const char *cursor = value;
  if (read_uint(&cursor, &seconds) && !*cursor)
    return seconds;
  time_t date = curl_getdate(value, NULL);
  time_t now = time(NULL);
  if (date >= 0 && now >= 0 && date >= now)
    return (uint64_t)(date - now);
  return UINT64_C(1) << (failures - 1);
}

static void finish_request(HttpWorker *worker, CURLcode result) {
  DownloadJob *job = worker->job;
  int64_t now = dm_monotonic_ms();
  bool timed_out = result == CURLE_OPERATION_TIMEDOUT;
  bool rate_limited = timed_out || worker->status == 429 || worker->status == 503 ||
                      (worker->kind == BOUNDED && result == CURLE_RECV_ERROR);
  char reply_origin[DB_HTTP_FINGERPRINT_SIZE] = {0};
  if (rate_limited) {
    char *effective = NULL;
    if (curl_easy_getinfo(worker->easy, CURLINFO_EFFECTIVE_URL, &effective) == CURLE_OK &&
        effective)
      origin_key(effective, reply_origin);
  }
  dm_mutex_lock(&job->lock);
  Segment *segment = &job->segments[worker->index];
  segment->active = false;
  job->active--;
  http_origin_leave(&worker->lease);
  http_fairness_release(&job->fair);
  if (job->restart)
    goto finished;
  bool failed = !worker->intentional_interrupt && !worker->boundary_abort &&
      (result != CURLE_OK || !worker->accept_body || worker->malformed ||
       segment->written < segment->remaining.end);
  if (job->ready && job->resumable && job->mirror_count && failed &&
      !job->error && !stopped(job)) {
    Mirror *source = worker->mirror;
    char reason[128];
    if (worker->deferred)
      snprintf(reason, sizeof(reason), "Redirect target cooling down");
    else if (worker->validator_changed)
      snprintf(reason, sizeof(reason), "Representation validator mismatch");
    else if (worker->malformed)
      snprintf(reason, sizeof(reason), "Range or representation length mismatch");
    else
      snprintf(reason, sizeof(reason), "HTTP %ld: %s", worker->status, curl_easy_strerror(result));
    if (rate_limited) {
      const char *origin = source ? source->origin : job->origin;
      uint64_t seconds = retry_seconds(worker->retry_after, 1);
      int64_t until = seconds > (uint64_t)(INT64_MAX - now) / 1000
                          ? INT64_MAX : now + (int64_t)seconds * 1000;
      shared_cooldown(*reply_origin ? reply_origin : origin, NULL, now, until);
      if (source && *reply_origin)
        memcpy(source->effective, reply_origin, sizeof(reply_origin));
    }
    if (source) {
      source->validated = false;
      if (!worker->deferred)
        source->disabled |= !rate_limited || ++source->failures > MAX_RETRIES;
      db_mirror_status(job->download->id, source->row.url,
                       source->disabled ? "rejected" : "cooldown", reason);
    } else {
      job->primary_disabled |= !rate_limited || ++job->rate_failures > MAX_RETRIES;
    }
    bool survivor = !job->primary_disabled;
    for (size_t i = 0; i < job->mirror_count; ++i)
      survivor |= !job->mirrors[i].disabled;
    if (!survivor) {
      /* Re-probe the primary from byte zero if it lost range support. */
      job->primary_disabled = false;
      job->discard_mirrors = true;
      job->restart = RESTART_PROBE;
      goto finished;
    }
    if (!record_interval(job, (ByteInterval){segment->start, segment->written}) ||
        (segment->written < segment->remaining.end &&
         !push_work(job, (Work){.range = {segment->written, segment->remaining.end}}))) {
      snprintf(job->failure, sizeof(job->failure), "%s", reason);
      job->error = -1;
    }
    goto finished;
  }
  if (!job->error && !stopped(job) && worker->status == 407) {
    job->error = ENGINE_PROXY_AUTH_REQUIRED;
    goto finished;
  }
  if (worker->status == 401 || worker->status == 403 || worker->status == 410 ||
      worker->unexpected_html) {
    if (worker->status >= 400)
      snprintf(job->failure, sizeof(job->failure), "HTTP %ld · %s",
               worker->status, DOWNLOAD_ADDRESS_EXPIRED_ERROR);
    job->error = ENGINE_ADDRESS_EXPIRED;
    goto finished;
  }
  if (job->download->verified_address && worker->kind == BOUNDED &&
      (worker->malformed || worker->validator_changed)) {
    job->error = ENGINE_ADDRESS_EXPIRED;
    goto finished;
  }
  if (worker->validator_changed) {
    job->restart = RESTART_PROBE;
    goto finished;
  }
  if (!job->error && worker->malformed) {
    if (worker->kind == WHOLE)
      job->error = -1;
    else
      job->restart = RESTART_WHOLE;
    goto finished;
  }
  if (job->ready && job->resumable &&
      !record_interval(job, (ByteInterval){segment->start, segment->written}))
    job->error = -1;
  if (job->error || stopped(job))
    goto finished;

  if (timed_out) {
    snprintf(job->failure, sizeof(job->failure), "Timeout");
  } else if (worker->status >= 400) {
    snprintf(job->failure, sizeof(job->failure), "HTTP %ld", worker->status);
  }
  if (rate_limited) {
    if (job->rate_failures < MAX_RETRIES)
      job->rate_failures++;
    uint64_t delay = retry_seconds(worker->retry_after, job->rate_failures);
    uint64_t delay_ms = delay > UINT64_MAX / 1000 ? UINT64_MAX : delay * 1000;
    if (timed_out) {
      // Spread retries without sharing a PRNG between worker threads.
      uint64_t salt = (uint64_t)now + (uint64_t)job->download->id * 193 +
                      worker->index * 157;
      delay_ms = (UINT64_C(250) << (job->rate_failures - 1)) + salt % 250;
    }
    int64_t until = delay_ms > (uint64_t)(INT64_MAX - now)
                        ? INT64_MAX : now + (int64_t)delay_ms;
    if (until > job->retry_at)
      job->retry_at = until;
    shared_cooldown(job->origin, NULL, now, until);
    if (reply_origin[0] && strcmp(reply_origin, job->origin) != 0)
      shared_cooldown(reply_origin, NULL, now, until);
    job->recovering = true;
    job->ramp_at = job->retry_at > INT64_MAX - RAMP_INTERVAL_MS
                       ? INT64_MAX : job->retry_at + RAMP_INTERVAL_MS;
    job->recovery_bytes = atomic_load(&job->download->bytes_downloaded);
    job->limit = job->limit > 1 ? job->limit / 2 : 1;
    if (timed_out)
      job->download->http_stream_limit = job->limit;
    unsigned retained = 0;
    for (unsigned i = 0; i < job->ceiling; i++) {
      Segment *other = &job->segments[i];
      if (other->active && !other->interrupted && ++retained > job->limit)
        interrupt_slot(job, i);
    }
  }
  bool complete = segment->written == segment->remaining.end;
  if (worker->accept_body &&
      ((result == CURLE_OK && (complete || worker->unknown_size)) ||
       (complete && (worker->boundary_abort || segment->shortened)))) {
    if (job->recovering && worker->kind == BOUNDED && !worker->intentional_interrupt &&
        job->limit < job->ceiling &&
        (!job->download->http_stream_limit || job->limit < job->download->http_stream_limit) &&
        worker->request_at >= job->retry_at &&
        now >= job->ramp_at && can_ramp(job, now) &&
        now >= shared_cooldown(job->origin, job->effective_origin, now, 0)) {
      job->limit++;
      job->ramp_at = now +
                    (job->download->http_googleusercontent ? GOOGLE_RAMP_MS : RAMP_INTERVAL_MS);
    }
    if (job->limit >= job->ceiling)
      job->recovering = false;
    goto finished;
  }

  if ((rate_limited && !job->ready) || (job->resumable && worker->kind != WHOLE)) {
    WorkHistory history = segment->history;
    if (!worker->intentional_interrupt)
      history.failures++;
    if (history.failures > MAX_RETRIES) {
      job->error = -1;
    } else if (!job->ready) {
      job->probe_claimed = false;
      worker->work.history = history;
    } else if (segment->written < segment->remaining.end &&
               !push_work(job, (Work){{segment->written, segment->remaining.end}, history})) {
      job->error = -1;
    } else if (complete && !worker->intentional_interrupt) {
      job->error = -1;
    }
  } else {
    job->error = -1;
  }
finished:
  if (job->restart || job->error)
    for (unsigned i = 0; i < job->ceiling; i++)
      atomic_store(&job->interrupt_transfer[i], true);
  dm_mutex_unlock(&job->lock);
}

static int worker_main(void *context) {
  HttpWorker *worker = context;
  DownloadJob *job = worker->job;
  char download_context[16];
  snprintf(download_context, sizeof(download_context), "%u", job->download->id);
  log_context_set("download", download_context);
  worker->easy = curl_easy_init();
  worker->multi = curl_multi_init();
  if (!worker->easy || !worker->multi) {
    dm_mutex_lock(&job->lock);
    job->error = -1;
    dm_mutex_unlock(&job->lock);
  } else {
    for (;;) {
      Claim claimed = claim_work(worker);
      if (claimed == NO_MORE)
        break;
      if (claimed == WAIT) {
        dm_thread_sleep_ms(POLL_MS);
        continue;
      }
      worker->deferred = false;
      worker->status = 0;
      worker->accept_body = worker->unknown_size = worker->boundary_abort = false;
      worker->headers_complete = worker->malformed = worker->validator_changed = false;
      worker->intentional_interrupt = false;
      CURLcode result = run_request(worker);
      if (worker->checking && result == CURLE_OK && worker->accept_body) {
        char *effective = NULL;
        curl_easy_getinfo(worker->easy, CURLINFO_EFFECTIVE_URL, &effective);
        dm_mutex_lock(&job->lock);
        origin_key(effective, worker->mirror->effective);
        Mirror *mirror = worker->mirror;
        if (job->request->trusted_sha256 && !mirror->pinned) {
          memcpy(mirror->etag, worker->response.etag, sizeof(mirror->etag));
          memcpy(mirror->last_modified, worker->response.last_modified,
                 sizeof(mirror->last_modified));
          mirror->pinned = true;
        }
        mirror->validated = true;
        if (!mirror->disabled)
          db_mirror_status(job->download->id, mirror->row.url, "validated", "");
        dm_mutex_unlock(&job->lock);
        worker->checking = false;
        worker->accept_body = false;
        result = run_request(worker);
      }
      if (worker->status == 407 && !stopped(job)) {
        LOG_WARN("HTTP 407: Proxy authentication required");
      } else if (result != CURLE_OK && !worker->boundary_abort &&
          !worker->intentional_interrupt && !stopped(job)) {
        char url[2048];
        log_redact_url(worker_url(worker), url, sizeof(url));
        LOG_WARN("HTTP transfer failed url='%s' http=%ld curl=%s",
                 url, worker->status, curl_easy_strerror(result));
      }
      finish_request(worker, result);
    }
  }
  if (worker->easy)
    curl_easy_cleanup(worker->easy);
  if (worker->multi)
    curl_multi_cleanup(worker->multi);
#ifdef _WIN32
  file_write_event_close(worker->write_event);
#endif
  log_context_clear();
  return 0;
}

static int compare_intervals(const void *left, const void *right) {
  uint64_t a = ((const ByteInterval *)left)->start;
  uint64_t b = ((const ByteInterval *)right)->start;
  return (a > b) - (a < b);
}

static size_t coalesce(ByteInterval *snapshot, size_t count) {
  qsort(snapshot, count, sizeof(*snapshot), compare_intervals);
  size_t length = 0;
  for (size_t i = 0; i < count; i++) {
    ByteInterval interval = snapshot[i];
    if (!length || interval.start > snapshot[length - 1].end)
      snapshot[length++] = interval;
    else if (interval.end > snapshot[length - 1].end)
      snapshot[length - 1].end = interval.end;
  }
  return length;
}

static void publish_checkpoint(Download *download, ByteInterval *snapshot, size_t count) {
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  download->chunk_count = count > QM_MAX_CHUNKS ? QM_MAX_CHUNKS : (int)count;
  for (int i = 0; i < download->chunk_count; i++) {
    ByteInterval interval = snapshot[i];
    uint64_t length = interval.end - interval.start;
    download->chunks[i] = (DownloadChunk){interval.start, interval.end - 1, length};
    atomic_store(&download->chunk_live_bytes[i], length);
  }
  dm_mutex_unlock(mutex);
}

static int checkpoint(DownloadJob *job, bool final) {
  dm_mutex_lock(&job->lock);
  bool resumable = job->resumable;
  FileHandle file = job->file;
  uint64_t epoch = job->write_epoch;
  if (!final && (!resumable || epoch == job->saved_epoch)) {
    dm_mutex_unlock(&job->lock);
    return 0;
  }
  size_t count = 0;
  ByteInterval *snapshot = NULL;
  if (resumable && epoch != job->saved_epoch) {
    size_t capacity = job->complete_count + job->ceiling;
    snapshot = capacity <= SIZE_MAX / sizeof(*snapshot)
                   ? malloc(capacity * sizeof(*snapshot)) : NULL;
    if (!snapshot) {
      dm_mutex_unlock(&job->lock);
      return -1;
    }
    count = job->complete_count;
    if (count)
      memcpy(snapshot, job->complete, count * sizeof(*snapshot));
    for (unsigned i = 0; i < job->ceiling; i++) {
      Segment *segment = &job->segments[i];
      if (segment->active && segment->written > segment->start)
        snapshot[count++] = (ByteInterval){segment->start, segment->written};
    }
  }
  dm_mutex_unlock(&job->lock);

  int result = 0;
  if (file != INVALID_FILE_HANDLE && (final || snapshot) && !file_handle_flush(file))
    result = -1;
  if (result == 0 && snapshot) {
    count = coalesce(snapshot, count);
    if (job->download->id)
      result = db_save_intervals(job->download->id, snapshot, count, job->fingerprint);
    if (result == 0) {
      job->saved_epoch = epoch;
      publish_checkpoint(job->download, snapshot, count);
    }
  }
  free(snapshot);
  return result;
}

/* Estimate how many slots can do useful work. Count pending assignments and
 * possible subdivisions, bounded by the existing split and speed policies. */
static unsigned stream_demand(DownloadJob *job, uint64_t cap, int64_t now, bool cooldown) {
  if (!job->ready)
    return cooldown ? job->active : 1;

  unsigned demand = 0;
  if (!cooldown)
    demand = job->pending_count < job->limit ? (unsigned)job->pending_count : job->limit;
  uint64_t request_ms = job->request_latency_ms > POLL_MS ? job->request_latency_ms : POLL_MS;
  bool can_split = !cooldown && job->parallel && split_fits_budget(job, cap, now);
  for (unsigned i = 0; i < job->ceiling && demand < job->limit; i++) {
    const Segment *segment = &job->segments[i];
    if (!segment->active || segment->interrupted || segment->written == segment->remaining.end)
      continue;
    unsigned parts = 1;
    uint64_t remaining = segment->remaining.end - segment->remaining.start;
    while (can_split && parts < job->limit &&
           segmenter_split_score(remaining / parts, segment->speed_bps, request_ms))
      parts *= 2;
    demand += parts;
  }
  return demand < job->limit ? demand : job->limit;
}

/* Request cancellation at the existing worker boundary. The worker keeps
 * its admission slot until curl has removed the request, then requeues any
 * missing bytes from its committed offset. */
static void yield_excess_streams(DownloadJob *job, unsigned allowance) {
  unsigned kept = 0;
  for (unsigned i = 0; i < job->ceiling; i++) {
    Segment *segment = &job->segments[i];
    if (segment->active && !segment->interrupted &&
        segment->written < segment->remaining.end && ++kept > allowance)
      interrupt_slot(job, i);
  }
}

static int run_job(DownloadJob *job) {
  HttpWorker *workers = calloc(MAX_WORKERS, sizeof(*workers));
  if (!workers)
    return -1;
  unsigned configured = (unsigned)job->config.max_connections_per_download;
  uint64_t received = atomic_load(&job->download->bytes_downloaded);
  if (!http_fairness_join(&job->fair, configured, received)) {
    free(workers);
    return -1;
  }
  dm_thread_t threads[MAX_WORKERS];
  unsigned started = 0;
  int64_t started_at = dm_monotonic_ms(), sampled_at = started_at;
  int64_t next_checkpoint = started_at + CHECKPOINT_MS, next_log = 0;
  uint64_t sampled_bytes = received;
  for (;;) {
    int64_t now = dm_monotonic_ms();
    uint64_t cap = effective_speed_cap(job);
    dm_mutex_lock(&job->lock);
    unsigned target = job->ready ? job->ceiling : 1;
    bool done = job->error || job->restart || stopped(job) ||
                (job->ready && !job->active && !job->pending_count);
    received = atomic_load(&job->download->bytes_downloaded);
    if (done) {
      http_fairness_update(&job->fair, 0, false, received, 0, now);
      dm_mutex_unlock(&job->lock);
      break;
    }

    bool cooldown = now < job->retry_at ||
                    now < shared_cooldown(job->origin, job->effective_origin, now, 0);
    if (cooldown && job->mirror_count && job->ready) {
      size_t source;
      cooldown = !choose_source(job, now, &source);
    }
    unsigned demand = stream_demand(job, cap, now, cooldown);
    unsigned productive = 0;
    for (unsigned i = 0; i < job->ceiling && productive < 2; i++) {
      const Segment *segment = &job->segments[i];
      if (segment->active && !segment->interrupted && segment->written > segment->start)
        productive++;
    }
    bool newcomer = !cooldown && now - started_at < FAIR_STARTUP_MS &&
                    (!job->write_epoch || (demand > 1 && productive < 2));
    uint64_t total = job->info.total_size;
    uint64_t remaining = total ? (received < total ? total - received : 0) : UINT64_MAX;
    http_fairness_update(&job->fair, demand, newcomer, received, remaining, now);
    HttpFairStatus fairness = http_fairness_status(&job->fair);
    unsigned streams = job->active;
    bool yielding = job->resumable && fairness.reclaim_needed;
    if (yielding)
      yield_excess_streams(job, fairness.allowance);
    bool waiting = demand > streams &&
                   (streams >= fairness.allowance || fairness.at_capacity ||
                    (fairness.split_held && job->ready && !job->pending_count));
    dm_mutex_unlock(&job->lock);

    if (fairness.jobs > 1 && !next_log)
      next_log = now + 150;
    if (fairness.jobs > 1 && now >= next_log) {
      uint64_t bytes = atomic_load(&job->download->bytes_downloaded);
      double useful = now > sampled_at && bytes >= sampled_bytes
                          ? (double)(bytes - sampled_bytes) / (now - sampled_at) *
                                (1000.0 / (1024 * 1024))
                          : 0.0;
      LOG_INFO("HTTP overlap streams=%u slots=%u useful=%.2f MiB/s fairness=%s cooldown=%s",
               streams, fairness.allowance, useful,
               yielding ? "yielding" : waiting ? "waiting" : "open",
               cooldown ? "waiting" : "clear");
      sampled_at = now;
      sampled_bytes = bytes;
      next_log = now + OVERLAP_LOG_MS;
    }
    while (started < target) {
      HttpWorker *worker = &workers[started];
      worker->job = job;
      worker->index = started;
      if (dm_thread_create(&threads[started], worker_main, worker) != 0) {
        dm_mutex_lock(&job->lock);
        job->error = -1;
        dm_mutex_unlock(&job->lock);
        break;
      }
      started++;
    }
    now = dm_monotonic_ms();
    if (now >= next_checkpoint) {
      if (checkpoint(job, false) != 0) {
        dm_mutex_lock(&job->lock);
        job->error = -1;
        dm_mutex_unlock(&job->lock);
      }
      next_checkpoint = now + CHECKPOINT_MS;
    }
    dm_thread_sleep_ms(POLL_MS);
  }
  for (unsigned i = 0; i < started; i++)
    atomic_store(&job->interrupt_transfer[i], true);
  for (unsigned i = 0; i < started; i++)
    dm_thread_join(&threads[i], NULL);
  http_fairness_leave(&job->fair);
  free(workers);
  if (!job->restart && checkpoint(job, true) != 0)
    return -1;
  return stopped(job) ? -1 : job->error;
}

int http_download_run(Download *download, const RequestContext *request,
                      FileHandle file, ByteInterval *complete, size_t count,
                      HttpPrepareOutput prepare) {
  queue_manager_set_site_error(download->id, "");
  DownloadJob job = {.download = download, .request = request, .prepare = prepare,
                     .file = file, .complete = complete, .complete_count = count,
                     .complete_capacity = count, .ceiling = 1, .limit = 1,
                     .starting_request = PROBE};
  if (dm_mutex_init(&job.lock) != 0) {
    if (file != INVALID_FILE_HANDLE)
      file_close(file);
    free(complete);
    return -1;
  }
  if (dm_mutex_init(&job.tls_lock) != 0) {
    dm_mutex_destroy(&job.lock);
    if (file != INVALID_FILE_HANDLE)
      file_close(file);
    free(complete);
    return -1;
  }
  job.tls_sessions = curl_share_init();
  if (job.tls_sessions &&
      (curl_share_setopt(job.tls_sessions, CURLSHOPT_USERDATA, &job) != CURLSHE_OK ||
       curl_share_setopt(job.tls_sessions, CURLSHOPT_LOCKFUNC, lock_session) != CURLSHE_OK ||
       curl_share_setopt(job.tls_sessions, CURLSHOPT_UNLOCKFUNC, unlock_session) != CURLSHE_OK ||
       curl_share_setopt(job.tls_sessions, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION) != CURLSHE_OK)) {
    curl_share_cleanup(job.tls_sessions);
    job.tls_sessions = NULL;
  }
  config_get(&job.config);
  origin_key(download->url, job.origin);
  download->http_googleusercontent |= googleusercontent_url(download->url);
  for (unsigned i = 0; i < MAX_WORKERS; i++) {
    atomic_init(&job.interrupt_transfer[i], false);
  }
  if (!count)
    download->http_mirror_assembly = false;
  DbMirror *rows = NULL;
  size_t mirrors = 0;
  if (!request->primary_only && db_list_mirrors(download->id, &rows, &mirrors) == 0 && mirrors) {
    job.mirrors = calloc(mirrors, sizeof(*job.mirrors));
    for (size_t i = 0; job.mirrors && i < mirrors; ++i) {
      if (count && strcmp(rows[i].status, "pending") != 0 && strcmp(rows[i].status, "failed") != 0)
        download->http_mirror_assembly = true;
      if (!strcmp(rows[i].status, "rejected") || !strcmp(rows[i].status, "failed"))
        continue;
      Mirror *mirror = &job.mirrors[job.mirror_count++];
      mirror->row = rows[i];
      origin_key(mirror->row.url, mirror->origin);
    }
  }
  download->http_mirror_assembly |= job.mirror_count != 0;
  job.scoped_redirects = mirrors || request->primary_only || request->sensitive;
  free(rows);
  int result = 0;
  if (count) {
    job.info.total_size = download->total_size;
    snprintf(job.info.etag, sizeof(job.info.etag), "%s", download->etag);
    snprintf(job.info.last_modified, sizeof(job.info.last_modified), "%s",
             download->last_modified);
    snprintf(job.validator, sizeof(job.validator), "%s",
             http_download_validator(download->etag, download->last_modified, true));
    job.ceiling = stream_ceiling(&job, job.info.total_size);
    job.limit = 1;
    job.ramp_at = dm_monotonic_ms() +
                  (download->http_googleusercontent ? GOOGLE_RAMP_MS : 0);
    job.ready = job.resumable = true;
    job.parallel = job.ceiling > 1;
    if (db_load_http_fingerprint(download->id, job.fingerprint) != 0 || !seed_resume(&job))
      result = -1;
    if (!job.fingerprint[0])
      fingerprint_url(download->url, job.fingerprint);
    job.rate_sample_at = job.last_split_at = dm_monotonic_ms();
    job.rate_sample_bytes = atomic_load(&download->bytes_downloaded);
  }
  for (unsigned generation = 0; result == 0; generation++) {
    result = run_job(&job);
    if (!job.restart)
      break;
    if (job.file != INVALID_FILE_HANDLE)
      file_close(job.file);
    job.file = INVALID_FILE_HANDLE;
    if (db_delete_chunks(download->id) != 0) {
      result = -1;
      break;
    }
    publish_checkpoint(download, NULL, 0);
    if (result != 0 || generation >= 2) {
      result = -1;
      break;
    }
    if (job.discard_mirrors)
      job.mirror_count = 0;
    job.complete_count = job.pending_count = 0;
    job.write_epoch = job.saved_epoch = 0;
    job.starting_request = job.restart == RESTART_WHOLE ? WHOLE : PROBE;
    job.ready = job.resumable = job.parallel = job.probe_claimed = false;
    job.limit = job.ceiling = 1;
    job.effective_origin[0] = '\0';
    job.restart = RESTART_NONE;
    atomic_store(&download->bytes_downloaded, 0);
  }
  if (job.file != INVALID_FILE_HANDLE)
    file_close(job.file);
  if (result != 0 && !stopped(&job) && job.failure[0]) {
    char existing[256];
    if (!queue_manager_get_error(download->id, existing, sizeof(existing)) || !existing[0])
      queue_manager_set_site_error(download->id, job.failure);
  }
  int64_t remaining_delay = job.retry_at - dm_monotonic_ms();
  if (result != 0 && !stopped(&job) && remaining_delay > 0) {
    time_t now = time(NULL);
    if (now >= 0) {
      time_t delay = (time_t)(remaining_delay / 1000 + (remaining_delay % 1000 != 0));
      dm_mutex_t *queue_lock = queue_manager_get_mutex();
      dm_mutex_lock(queue_lock);
      download->next_retry_at = now + delay;
      dm_mutex_unlock(queue_lock);
    }
  }
  free(job.complete);
  free(job.pending);
  free(job.mirrors);
  LOG_INFO("HTTP transfer requests=%u peak_streams=%u new_connections=%llu",
           job.requests, job.peak_streams, (unsigned long long)job.new_connections);
  if (job.tls_sessions)
    curl_share_cleanup(job.tls_sessions);
  dm_mutex_destroy(&job.tls_lock);
  dm_mutex_destroy(&job.lock);
  return result;
}
