// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef CORE_QUEUE_MANAGER_H
#define CORE_QUEUE_MANAGER_H

#include "download_record.h"
#include "../platform/bandwidth.h"
#include "../platform/file_io.h"
#include "../platform/ipc_protocol.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QM_MAX_CHUNKS 16 // keep in sync with segmenter.h's MAX_WORKERS

typedef struct Category Category;
/* Chooses a stored category by extension; unknown names use Default. */
bool category_for_filename(const char *name, Category *out);
const Category *category_match(const Category *categories, size_t count,
                               const char *name, const char *mime, uint32_t override_id);
bool category_resolve(const char *name, const char *mime, uint32_t override_id,
                      Category *out);
bool category_destination(const char *base_path, const char *name,
                          const Category *category, char *out, size_t capacity);

/* Internal engine selector; persisted independently of request credentials. */
typedef enum {
  DOWNLOAD_MEDIA_NONE = 0, DOWNLOAD_MEDIA_HLS = 1,
  DOWNLOAD_MEDIA_DASH = 2, DOWNLOAD_MEDIA_VIDEO = 3
} DownloadMediaKind;

/* Request options (supplied by the user) */
typedef struct RequestOptions {
  DownloadMediaKind media_kind;
  bool site_grab; // legacy persisted external-site flag; execution is disabled
  bool site_grab_public; // legacy persisted consent flag
  char site_format_id[64]; // legacy persisted format ID
  bool strict_stream;
  char stream_layout[STREAM_LAYOUT_SIZE];
  bool site_format_has_audio;
  bool public_audio_context; // only a companion URL and optional public player origin
  char media_cover_base64[IPC_MEDIA_COVER_BASE64_MAX + 1];
  char media_title[385], media_author[257]; // optional browser metadata
  char media_refresh_url[2048]; // memory-only replacement manifest address
  char hls_audio_url[2048]; // ephemeral companion playlist
  char youtube_sabr_url[2048]; // ephemeral, signed browser stream URL
  char youtube_request_b64[22000]; // ephemeral, includes playback token
  uint32_t youtube_height; // selected adaptive track height in pixels
  uint64_t browser_expected_size; // advertised by the browser; never persisted
  char cookie[4097];
  char referrer[2049];
  char user_agent[257]; // ephemeral browser override only
  bool browser_context; // never serialize captured fields to SQLite
  char extra_headers[4096]; // raw "Key: Value" lines separated by '\n'
  /* Borrowed only during the synchronous database insert. */
  const char *const *initial_mirrors;
  unsigned initial_mirror_count;
  char expected_sha256[129]; // Up to 128 hex chars + NUL, empty = no check
  uint64_t speed_limit_bps; // 0 = use daemon default
  char auth_user[128];
  char auth_password[256];
  bool negotiated_auth;
  uint32_t queue_id; // 0 = default queue
  uint32_t category_id; // explicit category, 0 = automatic
  bool auto_category_directory;
  char category_mime[128];
} RequestOptions;

/* Chunk descriptor (one segment of a download) */
typedef struct {
  uint64_t range_start;
  uint64_t range_end;  // inclusive
  uint64_t bytes_done; // >= (range_end - range_start + 1) → complete
} DownloadChunk;

/* Download state enumeration */
typedef enum {
  DOWNLOAD_QUEUED,
  DOWNLOAD_ACTIVE,
  DOWNLOAD_PAUSED,
  DOWNLOAD_DONE,
  DOWNLOAD_ERROR,
  DOWNLOAD_CANCELED,
} DownloadStatus;

/* Full download entry */
typedef struct Download {
  uint32_t id;
  DownloadMediaKind media_kind; // immutable after queue publication
  bool site_grab; // immutable after queue publication; persisted
  bool site_grab_public; // immutable after queue publication; persisted
  char site_format_id[64]; // immutable after queue publication; persisted
  bool strict_stream;
  char stream_layout[STREAM_LAYOUT_SIZE];
  bool site_format_has_audio;
  char source_page[2049]; // navigation only; never reused as HTTP credentials
  char last_error[256]; // queue mutex; redacted diagnostic
  uint32_t queue_id; // 1 = default queue; 0 maps to default for old rows
  time_t created_at;
  char url[2048];
  char dest_path[1024];
  char etag[256];
  char last_modified[128];
  uint64_t total_size;
  DownloadStatus status;
  bool verified_address; // refreshed HTTP checkpoints require explicit restart on mismatch
  bool worker_owned; // queue mutex; held until scheduler joins the worker
  int priority;
  float progress;
  struct Download *next;

  _Atomic bool finishing; // local processing after transfer; never persisted
  _Atomic bool cancel_requested;
  BandwidthLimiter bandwidth;
  _Atomic uint64_t speed_limit;
  _Atomic bool pause_requested;
  _Atomic uint64_t bytes_downloaded;
  _Atomic uint64_t chunk_live_bytes[QM_MAX_CHUNKS];
  DownloadTransferMetrics transfer_metrics; // guarded by queue mutex
  uint64_t estimated_total_size; // queue mutex; never persisted
  uint64_t browser_expected_size; // queue mutex; set while queued

  DownloadChunk chunks[QM_MAX_CHUNKS];
  int chunk_count;
  bool reserved_file;
  enum { HTTP_OUTPUT_DIRECT, HTTP_OUTPUT_STAGED, HTTP_OUTPUT_READY } http_output;
  bool has_file_identity;
  FileIdentity file_identity;
#ifdef _WIN32
  bool media_pending_scan; // queue mutex; committed media can resume without browser context
#endif
  bool schedule_paused; // queue mutex; persisted so only scheduled pauses resume
  _Atomic bool auto_filename; // daemon may replace URL-derived name after probe
  int retry_count;
  time_t next_retry_at;
  unsigned http_stream_limit; // HTTP worker-owned, retained across scheduler retries
  bool http_mirror_assembly; // HTTP worker-owned, may include resumed bytes
  bool http_googleusercontent; // includes the effective host of a previous attempt

  struct CurlHeadCache *head_cache; // queue mutex; download-owned, never persisted
  RequestOptions *request;
  void *media_checkpoint; // worker-owned, memory-only cursor and scratch files
  void (*free_media_checkpoint)(void *);
  RequestOptions *pending_media_request; // installed only after worker join
  bool requires_browser_context; // persisted marker for ephemeral HTTP credentials
  /* request is installed before publication or under the queue mutex. The engine
   * owns its reads until all curl workers join; terminal status then clears it. */
} Download;

/* Progress snapshots (for external reporting) */
typedef struct {
  uint32_t id;
  uint64_t bytes_downloaded;
  uint64_t total_size;
  uint64_t estimated_total_size;
  DownloadTransferMetrics transfer_metrics;
} DownloadProgressSnapshot;

typedef struct {
  uint32_t download_id;
  uint64_t range_start;
  uint64_t bytes_done;
} ChunkProgressSnapshot;

typedef struct {
  DownloadMediaKind media_kind;
  bool address_expired;
  bool finishing;
  DownloadStatus status;
  uint64_t total_size;
  uint64_t estimated_total_size;
  uint64_t bytes_downloaded;
  char dest_path[1024];
  int chunk_count;
  DownloadChunk chunks[QM_MAX_CHUNKS];
  DownloadTransferMetrics transfer_metrics;
} DownloadRuntimeSnapshot;

/* Queue lifecycle. */

/** Add a new download to the queue. Returns its ID (0 on failure). */
uint32_t queue_manager_add(const char *url, const char *dest_path,
                           const RequestOptions *opts);
uint32_t queue_manager_add_auto(const char *url, const char *dest_path,
                                const RequestOptions *opts);

/** Insert an already-constructed Download (used on daemon restore). */
void queue_manager_add_existing(Download *d);

/** Make sure new IDs start at least from min_next_id. */
void queue_manager_seed_next_id(uint32_t min_next_id);

/** Remove a download from the queue (thread‑safe). */
void queue_manager_remove(uint32_t id);
/* Caller owns the download or has stopped it and prevents another worker. */
int queue_manager_remove_owned_output(Download *download);
/* Caller holds queue_manager_get_mutex(). Removes only a non-ACTIVE entry and
 * leaves its destination file untouched. Returns true if an entry was freed. */
bool queue_manager_forget_locked(uint32_t id);
/* Caller holds queue_manager_get_mutex(); missing entries are safe to delete
 * from persistent history. */
bool queue_manager_can_forget_locked(uint32_t id);
bool queue_manager_has_workers_locked(void);

/* Named queues persist in SQLite. queue_list allocates *out; caller frees it. */
int queue_list(Queue **out, size_t *count);
int queue_get(uint32_t id, Queue *out);
int queue_create(const Queue *q, uint32_t *out_id);
int queue_update(const Queue *q);
int queue_delete(uint32_t id); // default queue (id 1) cannot be deleted
int queue_reorder(uint32_t id, int new_priority);
/* Apply one queue's schedule under the queue mutex; resume IDs are returned
 * for broadcasts after unlocking. */
int queue_manager_apply_schedule(uint32_t queue_id, bool active,
                                 uint32_t *resumed_ids, int capacity);
/* Caller holds queue mutex after deleting a named queue. */
void queue_manager_reassign_queue_locked(uint32_t old_id);

/* Queue queries. */

/** Return the Download structure for the given ID, or NULL. */
Download *queue_manager_find_by_id(uint32_t id);

/** Return the highest‑priority QUEUED download, or NULL. */
Download *queue_manager_find_next_queued(void);

/** Count downloads with a specific status (locks internally). */
int queue_manager_count_by_status(DownloadStatus s);

/** Same as above, but caller must hold the queue mutex. */
int queue_manager_count_by_status_locked(DownloadStatus s);

/** Read a download status without exposing the queue entry pointer. */
bool queue_manager_get_status(uint32_t id, DownloadStatus *out_status);
bool queue_manager_get_media_kind(uint32_t id, DownloadMediaKind *out);
bool queue_manager_get_site_grab(uint32_t id, bool *out);
bool queue_manager_get_site_public(uint32_t id, bool *out);
bool queue_manager_get_site_format(uint32_t id, char out[64], bool *has_audio);
bool queue_manager_get_error(uint32_t id, char *out, size_t capacity);
void queue_manager_set_site_error(uint32_t id, const char *error);
bool queue_manager_get_runtime_snapshot(uint32_t id,
                                        DownloadRuntimeSnapshot *out);

/** Fill `out` with up to `max` active download progress snapshots. */
int queue_manager_snapshot_active_progress(DownloadProgressSnapshot *out,
                                           int max);

/* Persist a daemon progress sample under the queue mutex. */
void queue_manager_set_transfer_metrics(uint32_t id,
                                        DownloadTransferMetrics metrics);

/** Fill `out` with up to `max` chunk progress snapshots. */
int queue_manager_snapshot_chunk_progress(ChunkProgressSnapshot *out, int max);

/* Status and control. */

/** Change the status of a download (thread‑safe). */
void queue_manager_update_status(uint32_t id, DownloadStatus new_status);

/** Request cancellation of a download. Returns true if found. */
bool queue_manager_cancel(uint32_t id);

/** Discard in-memory resume data after a canceled file is removed. */
void queue_manager_clear_resume_state(uint32_t id);

/** Request pause. Returns true if found. */
bool queue_manager_set_speed_limit(uint32_t id, uint64_t cap);
bool queue_manager_pause(uint32_t id);

/** Request resume. Returns true if found. */
bool queue_manager_resume(uint32_t id);
/* Returns IpcResult. Probe without queue lock; commit only an unchanged snapshot. */
void queue_manager_discard_media_checkpoint(Download *download);

static inline const char *queue_manager_media_url(const Download *d) {
  return d->request && d->request->media_refresh_url[0]
             ? d->request->media_refresh_url : d->url;
}
void queue_manager_finish_media_refresh_locked(Download *d);
bool queue_manager_refresh_source(uint32_t id, char source[2049]);
int queue_manager_replace_address(uint32_t id, const char *url, const RequestOptions *session, bool force);
int queue_manager_refresh_url(uint32_t id);
/* 1 = installed and resumed; 0 = not eligible; -1 = allocation/persistence error. */
int queue_manager_refresh_browser_context(uint32_t id,
                                           const RequestOptions *options);
/* Shutdown only, after scheduler workers have joined. */
void queue_manager_clear_browser_contexts(void);

/* Internal access. */

/** Return the global queue mutex (for external locking). */
void *queue_manager_get_mutex(void);

#ifdef __cplusplus
}
#endif

#endif /* CORE_QUEUE_MANAGER_H */
