// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PERSISTENCE_DB_H
#define PERSISTENCE_DB_H

#include "../engine/segmenter.h"
#include "../core/download_record.h"
#include "../core/queue_manager.h"
#include "../platform/file_io.h"
#include "../platform/ipc_socket.h" // for IpcDownloadDetails
#include "../platform/media_storage.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Row types for bulk queries */

typedef struct {
  uint64_t range_start;
  uint64_t range_end;
  uint64_t bytes_done;
} DbChunkRow;

/* Lightweight list row; request details are fetched on demand. */
typedef DownloadListRecord DbDownloadRow;

/* Validated JSON import fields; strings are borrowed until the call returns. */
typedef struct {
  uint32_t id;
  const char *url, *dest_path, *status;
  const char *cookie, *referrer, *extra_headers, *auth_user;
  uint64_t total_size;
  uint32_t media_kind; // 0 ordinary, 1 HLS, 2 DASH, 3 video
  bool site_grab;
  bool requires_browser_context;
} DbImportRow;

/* The daemon owns this operation. 0 success, -2 active jobs, -1 DB/backup
 * failure. Merge keeps existing IDs; replace creates a SQLite backup first. */
int db_import_history(const DbImportRow *rows, size_t count, bool replace);
/* Apply settings after the backup and staged history writes, before commit. */
int db_replace_history(const DbImportRow *rows, size_t count,
                       bool (*apply_settings)(void *), void *context);

typedef struct Category {
  uint32_t id;
  char name[128];
  char extensions[512]; // comma-separated lowercase tokens without dots
  char default_dir[1024]; // empty = use configured download directory
  int64_t created_at; // Unix seconds
  char mime[512];
} Category;

/* Category storage. Caller frees *out from db_category_list. */
int db_category_list(Category **out, size_t *count);
int db_category_create(const Category *category, uint32_t *out_id);
int db_category_update(const Category *category);
int db_category_delete(uint32_t id); // Default (id 1) cannot be deleted
int db_assign_category(uint32_t category, const uint32_t *ids, size_t count);
int db_category_preferences(uint32_t id, uint32_t *category, bool *manual,
                            bool *auto_route);
int db_finish_auto_destination(uint32_t id, const char *path, uint32_t category,
                               const FileIdentity *identity);

typedef int (*DbDownloadVisitor)(const DbDownloadRow *row, void *ctx);

/* Database lifecycle. */

int db_init(const char *db_path);
void db_close(void);

/* Download persistence. */

int db_insert_download(uint32_t id, const char *url, const char *dest_path,
                       const RequestOptions *opts);
int db_insert_reserved_download(uint32_t id, const char *url,
                                const char *dest_path,
                                const RequestOptions *opts);
int db_insert_reserved_download_auto(uint32_t id, const char *url,
                                     const char *dest_path,
                                     const RequestOptions *opts);
#ifdef _WIN32
typedef struct {
  char path[IPC_MAX_PATH_LEN], companion[IPC_MAX_PATH_LEN];
  char scan_error[256]; // populated by publication recovery
  FileIdentity primary_identity, companion_identity;
  uint64_t size;
  bool has_primary_identity, has_companion_identity;
} DbOwnedMedia;

typedef struct {
  char reservation[IPC_MAX_PATH_LEN];
  FileIdentity reservation_identity;
  char primary_name[MEDIA_STAGE_NAME_MAX], companion_name[MEDIA_STAGE_NAME_MAX];
  DbOwnedMedia output;
} DbMediaPublication;

int db_get_owned_media(uint32_t id, DbOwnedMedia *out);
/* Write the intent before changing any public name. */
int db_save_media_publication(uint32_t id, const DbMediaPublication *publication);
/* 1 found, 0 absent, -1 database or invalid stored values. */
int db_load_media_publication(uint32_t id, DbMediaPublication *publication);
int db_delete_media_publication(uint32_t id);
int db_complete_media_outputs_owned(uint32_t id, const DbOwnedMedia *output);
int db_record_media_scan_failure(uint32_t id, const char *error);

int db_insert_owned_download(uint32_t id, const char *url, const char *path,
                             const RequestOptions *opts, bool auto_filename,
                             const FileIdentity *identity);
int db_set_owned_output(uint32_t id, const char *path,
                        const FileIdentity *identity);
#endif
/* 0 = deleted, 1 = refused by status, 2 = not found, -1 = database or file error.
 * Only DONE downloads may delete files. A missing file allows history removal. */
int db_delete_download(uint32_t id, int delete_file);
int db_complete_media_outputs(uint32_t id, const char *path, const char *companion, uint64_t size);
int db_get_companion_path(uint32_t id, char *out, size_t out_size);
int db_update_output_paths(uint32_t id, const char *path, const char *companion);
int db_update_site_error(uint32_t id, const char *redacted_error);
int db_update_media_output(uint32_t id, const char *path, uint64_t size);
int db_update_resolved_destination(uint32_t id, const char *dest_path);
bool db_destination_exists(const char *dest_path);
int db_set_http_output(uint32_t id, int state);
int db_update_status(uint32_t id, const char *status);
#ifndef _WIN32
int db_set_posix_output(uint32_t id, const FileIdentity *identity);
/* Returns 1 for a saved identity, 0 for a legacy reservation, or -1 on error. */
int db_get_posix_output(uint32_t id, FileIdentity *identity);
#endif
int db_update_total_size(uint32_t id, uint64_t total_size);
/* One SQL statement; failure leaves all metadata unchanged. */
int db_replace_address(uint32_t id, const char *url, uint64_t size, const char *etag,
                       const char *modified, const RequestOptions *options, bool restart);
int db_refresh_download(uint32_t id, const char *url, uint64_t total_size,
                         const char *etag, const char *last_modified);
int db_update_http_validators(uint32_t id, const char *etag,
                              const char *last_modified, bool strong_last_modified);
bool db_http_has_strong_date(uint32_t id);
int db_update_validators(uint32_t id, const char *etag,
                         const char *last_modified);

/* Replace durable coverage atomically. Load coalesces legacy chunk prefixes
 * and returns 1 if coverage exceeds the representation or output length.
 * The caller owns the returned interval array. */
#define DB_HTTP_FINGERPRINT_SIZE 65
int db_save_intervals(uint32_t id, const ByteInterval *intervals, size_t count,
                      const char *fingerprint);
int db_load_http_fingerprint(uint32_t id, char out[DB_HTTP_FINGERPRINT_SIZE]);
int db_load_intervals(uint32_t id, uint64_t total, uint64_t on_disk,
                      ByteInterval **out, size_t *count);

/* Chunk persistence for resume support. */

int db_insert_chunk(uint32_t download_id, uint64_t range_start,
                    uint64_t range_end);
int db_update_chunk_progress(uint32_t download_id, uint64_t range_start,
                             uint64_t bytes_done);
int db_update_chunk_range(uint32_t download_id, uint64_t range_start,
                          uint64_t new_range_end);
int db_delete_chunks(uint32_t download_id);

/* Bulk queries and queue restore. */

int db_load_chunks(uint32_t download_id, DbChunkRow *out, int max);
int db_list_all_downloads(DbDownloadRow *out, int max);
int db_count_downloads(int max);
int64_t db_count_downloads_total(void);
int db_visit_downloads(DbDownloadVisitor visitor, void *ctx, int max);
int db_visit_downloads_page(DbDownloadVisitor visitor, void *ctx,
                            uint32_t offset, uint32_t limit);
uint32_t db_get_max_id(void);

/* normalized is a url_normalize() result. Returns 1 if a queued, active or
 * paused row matches, 0 if absent, -1 on query error. */
typedef struct {
  char url[IPC_MAX_URL_LEN];
  char status[16];
  char last_error[256];
} DbMirror;

int db_list_mirrors(uint32_t id, DbMirror **out, size_t *count);
int db_remove_mirror(uint32_t id, const char *url);
int db_mirror_status(uint32_t id, const char *url, const char *status, const char *error);
int db_add_mirror(uint32_t id, const char *url);
int db_find_active_by_url(const char *normalized, uint32_t *out_id);

/** Single-row fetch of the heavy request-options fields for one download.
    Returns 0 on success (found), -1 if not found or on error. */
int db_get_download_details(uint32_t id, IpcDownloadDetails *out);

/** Restore interrupted downloads from the database into memory. */
int db_restore_queue(void);
int db_set_speed_limit(uint32_t id, uint64_t cap);
int db_set_schedule_paused(uint32_t id, bool paused);
int db_resume_media_session(uint32_t id);
int db_resume_scheduled_download(uint32_t id);
/* 1 once after a five-second all-DONE interval, 0 otherwise, -1 on error. */
int db_record_queue_usage(uint32_t id, int64_t now, uint64_t bytes);
bool db_queue_quota_available(const Queue *q, int64_t now);
void db_prune_queue_usage(int64_t now);
int db_queue_post_action_due(uint32_t queue_id, int64_t now_seconds);

#ifdef __cplusplus
}
#endif

#endif /* PERSISTENCE_DB_H */
