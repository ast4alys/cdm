// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "engine_runner.h"

#include "../core/queue_manager.h"
#include "../persistence/db.h"
#include "../platform/curl_client.h"
#include "../platform/file_io.h"
#include "../platform/diskspace.h"
#include "../platform/paths.h"
#include "../platform/thread.h"
#include "../platform/spawn.h"
#include "../utils/config.h"
#include "../utils/log.h"
#include "../utils/path.h"
#include "finalize.h"
#include "hls.h"
#include "media_assets.h"
#include "media_publication.h"
#include "dash.h"
#include "youtube_download.h"
#include "segmenter.h"
#include "worker_pool.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* Types & callback */

typedef struct {
  struct Download *d;
  _Atomic uint64_t **progress_slots;
} SplitCallbackCtx;

static void lock_rebalance_mutation(void *userdata) {
  (void)userdata;
  dm_mutex_lock((dm_mutex_t *)queue_manager_get_mutex());
}

static void unlock_rebalance_mutation(void *userdata) {
  (void)userdata;
  dm_mutex_unlock((dm_mutex_t *)queue_manager_get_mutex());
}

/**
 * Called by the rebalance pool when it decides to split a chunk.
 * Shrinks the victim chunk and appends a new chunk at the end of the
 * array, persisting both changes to the database.
 */
static void on_rebalance_split(void *userdata, uint64_t victim_start,
                               uint64_t new_start, uint64_t new_end) {
  SplitCallbackCtx *sctx = (SplitCallbackCtx *)userdata;
  struct Download *d = sctx->d;

  LOG_INFO("Download %u: rebalance split — chunk tail [%llu-%llu) handed off",
           d->id, (unsigned long long)new_start,
           (unsigned long long)(new_end - 1));

  /* shrink the victim */
  for (int j = 0; j < d->chunk_count; j++) {
    if (d->chunks[j].range_start == victim_start) {
      d->chunks[j].range_end = new_start - 1;
      db_update_chunk_range(d->id, victim_start, new_start - 1);
      break;
    }
  }

  if (d->chunk_count >= QM_MAX_CHUNKS)
    return;

  /* append new chunk */
  int idx = d->chunk_count;
  d->chunks[idx] = (DownloadChunk){new_start, new_end - 1, 0};
  d->chunk_count++;
  atomic_store(&d->chunk_live_bytes[idx], 0);
  if (sctx->progress_slots)
    sctx->progress_slots[idx] = &d->chunk_live_bytes[idx];
  db_insert_chunk(d->id, new_start, new_end - 1);
}

/* Helpers */

static bool is_valid_url(const char *url) {
  return (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0);
}

static bool chunk_is_complete(const DownloadChunk *c) {
  return c->bytes_done >= (c->range_end - c->range_start + 1);
}

#ifdef _WIN32
/* Auto-naming happens before the first write. Exchange the empty reservation
 * only after SQLite accepts the new name. */
static int reserve_auto_destination(struct Download *d, const char *requested,
                                    char *resolved, size_t size,
                                    FileIdentity *identity) {
  if (!cdm_path_download_destination_allowed(requested))
    return 0; /* Keep the URL-derived name if the server's name is unusable. */
  for (unsigned int attempt = 0; attempt < 1000000; ++attempt) {
    if (!path_make_unique_except(requested, d->dest_path, resolved, size))
      return -1;
    if (!d->reserved_file || strcmp(resolved, d->dest_path) == 0)
      return 0;
    int result = file_download_reserve(resolved, 0, identity);
    if (result != -2)
      return result;
  }
  return -1;
}
#endif

static int resolve_auto_filename(struct Download *d, const FileInfo *info) {
  if (!atomic_load(&d->auto_filename) || d->chunk_count > 0)
    return 0;

  char old_path[sizeof(d->dest_path)];
  memcpy(old_path, d->dest_path, sizeof(old_path));
  char resolved[sizeof(d->dest_path)];
  memcpy(resolved, old_path, sizeof(resolved));
  char from_header[512];
  bool header_name = path_filename_from_disposition(
      info->content_disposition, from_header, sizeof(from_header));
#ifdef _WIN32
  FileIdentity old_identity = d->file_identity;
  FileIdentity new_identity = {0};
#endif

  if (header_name) {
    const char *filename = path_last_component(old_path);
    if (filename != old_path) {
      char directory[sizeof(old_path)];
      size_t length = (size_t)(filename - old_path);
      memcpy(directory, old_path, length);
      directory[length] = '\0';
      char requested[sizeof(old_path)];
      if (path_join(directory, from_header, requested, sizeof(requested)) &&
          strcmp(requested, old_path) != 0) {
#ifdef _WIN32
        if (reserve_auto_destination(d, requested, resolved, sizeof(resolved),
                                     &new_identity) != 0)
          return -1;
#else
        bool linked = !d->reserved_file;
        for (int attempt = 0; attempt < 1000000; attempt++) {
          if (!path_make_unique_except(requested, d->reserved_file ? old_path : NULL,
                                       resolved, sizeof(resolved)))
            return -1;
          if (!d->reserved_file)
            break;
          if (strcmp(resolved, old_path) == 0 || link(old_path, resolved) == 0) {
            linked = true;
            break;
          }
          if (errno != EEXIST)
            return -1;
        }
        if (!linked)
          return -1;
#endif
      }
    }
  }

  bool moved = strcmp(old_path, resolved) != 0;
  dm_mutex_t *mutex = (dm_mutex_t *)queue_manager_get_mutex();
  dm_mutex_lock(mutex);
#ifdef _WIN32
  int persisted = moved && d->reserved_file
                      ? db_set_owned_output(d->id, resolved, &new_identity)
                      : db_update_resolved_destination(d->id, resolved);
#else
  int persisted = db_update_resolved_destination(d->id, resolved);
#endif
  if (persisted == 0) {
    snprintf(d->dest_path, sizeof(d->dest_path), "%s", resolved);
#ifdef _WIN32
    if (moved && d->reserved_file)
      d->file_identity = new_identity;
#endif
    atomic_store(&d->auto_filename, false);
  }
  dm_mutex_unlock(mutex);
#ifdef _WIN32
  if (moved && d->reserved_file) {
    const char *discard = persisted == 0 ? old_path : resolved;
    const FileIdentity *identity = persisted == 0 ? &old_identity : &new_identity;
    if (file_download_remove_owned(discard, identity) != 0)
      LOG_WARN("Could not remove old reservation for download %u", d->id);
  }
  return persisted == 0 ? 0 : -1;
#else
  if (persisted != 0) {
    if (moved && d->reserved_file)
      unlink(resolved);
    return -1;
  }
  if (moved && d->reserved_file && unlink(old_path) != 0)
    LOG_WARN("Could not remove old reserved destination: %s", old_path);
  return 0;
#endif
}

static void remove_partial_file(struct Download *d) {
#ifdef _WIN32
  if (queue_manager_remove_owned_output(d) != 0)
    LOG_WARN("Could not remove owned output for download %u", d->id);
#else
  unlink(d->dest_path);
#endif
}

static bool checkpoint_saved(int result) {
#ifdef _WIN32
  return result == 0;
#else
  /* Linux also runs this engine with transient downloads. */
  (void)result;
  return true;
#endif
}

/**
 * Discard all chunk state for a download.  If `also_delete_file` is true
 * the destination file is removed from disk.
 */
static int clear_resume_state(struct Download *d, bool also_delete_file) {
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  if (!checkpoint_saved(db_delete_chunks(d->id))) {
    dm_mutex_unlock(mutex);
    return -1;
  }
  memset(d->chunks, 0, sizeof(d->chunks));
  d->chunk_count = 0;
  d->total_size = 0;
  d->progress = 0.0f;
  atomic_store(&d->bytes_downloaded, 0);
  for (int i = 0; i < QM_MAX_CHUNKS; i++)
    atomic_store(&d->chunk_live_bytes[i], 0);
  int saved = db_update_total_size(d->id, 0);
  dm_mutex_unlock(mutex);
  if (also_delete_file && d->dest_path[0] != '\0')
    remove_partial_file(d);
  return checkpoint_saved(saved) ? 0 : -1;
}

#ifdef _WIN32
static int compare_chunk_start(const void *left, const void *right) {
  uint64_t a = ((const DownloadChunk *)left)->range_start;
  uint64_t b = ((const DownloadChunk *)right)->range_start;
  return (a > b) - (a < b);
}

static bool valid_checkpoint(const struct Download *d, uint64_t size,
                             uint64_t on_disk, uint64_t *received) {
  if (!size || d->total_size != size || on_disk != size ||
      d->chunk_count < 1 || d->chunk_count > QM_MAX_CHUNKS)
    return false;
  DownloadChunk sorted[QM_MAX_CHUNKS];
  memcpy(sorted, d->chunks, (size_t)d->chunk_count * sizeof(*sorted));
  qsort(sorted, (size_t)d->chunk_count, sizeof(*sorted), compare_chunk_start);
  uint64_t next = 0, written = 0;
  for (int i = 0; i < d->chunk_count; ++i) {
    const DownloadChunk *chunk = &sorted[i];
    if (chunk->range_start != next || chunk->range_end < next ||
        chunk->range_end >= size || chunk->bytes_done > chunk->range_end - next + 1)
      return false;
    written += chunk->bytes_done;
    next = chunk->range_end + 1;
  }
  if (next != size)
    return false;
  *received = written;
  return true;
}

static void report_disk_full(struct Download *d) {
  queue_manager_set_site_error(d->id, "Insufficient disk space");
  LOG_WARN("Insufficient disk space for download %u", d->id);
}

static int allocate_owned_output(struct Download *d, uint64_t size) {
  if (!d->has_file_identity) {
    int result = file_download_reserve(d->dest_path, 0, &d->file_identity);
    if (result != 0)
      return result;
    if (db_set_owned_output(d->id, d->dest_path, &d->file_identity) != 0) {
      (void)file_download_remove_owned(d->dest_path, &d->file_identity);
      return -1;
    }
    d->reserved_file = true;
    d->has_file_identity = true;
  }
  int result = file_download_reset_owned(d->dest_path, size, &d->file_identity);
  if (result != 0 && GetLastError() == ERROR_FILE_INVALID)
    return -2;
  if (result != 0 && file_download_disk_full())
    report_disk_full(d);
  return result;
}
#endif

typedef struct {
  struct Download *download;
  char *primary, *companion;
  bool moving_primary;
} QuarantineUpdate;

static bool persist_quarantine_path(const char *path, void *context) {
  QuarantineUpdate *update = context;
  struct Download *d = update->download;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  int saved = db_update_output_paths(d->id,
      update->moving_primary ? path : update->primary,
      update->moving_primary ? update->companion : path);
  if (saved == 0) {
    char *destination = update->moving_primary ? update->primary : update->companion;
    snprintf(destination, sizeof(d->dest_path), "%s", path);
    if (update->moving_primary)
      snprintf(d->dest_path, sizeof(d->dest_path), "%s", path);
  }
  dm_mutex_unlock(mutex);
  return saved == 0;
}

static int scan_published_outputs(struct Download *d) {
  atomic_store(&d->finishing, true);
  DownloadManagerConfig config;
  config_get(&config);
  if (!config.scanner_command[0])
    return 0;
  char primary[sizeof(d->dest_path)];
  char companion[sizeof(d->dest_path)] = {0};
  dm_mutex_t *mutex = (dm_mutex_t *)queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  memcpy(primary, d->dest_path, sizeof(primary));
  dm_mutex_unlock(mutex);
#ifdef _WIN32
  DbOwnedMedia metadata;
  bool metadata_failed = db_get_owned_media(d->id, &metadata) != 0;
  if (!metadata_failed)
    memcpy(companion, metadata.companion, sizeof(companion));
#else
  bool metadata_failed = db_get_companion_path(d->id, companion,
                                                sizeof(companion)) != 0;
#endif
  if (metadata_failed)
    LOG_ERROR("Download %u: scanner could not load output metadata", d->id);
  char *outputs[] = {primary, companion};
  const char *failure = metadata_failed ? "Scanner could not load output metadata" : NULL;
#ifdef _WIN32
  FileIdentity identities[2];
  FileHandle held[2] = {INVALID_FILE_HANDLE, INVALID_FILE_HANDLE};
  for (size_t i = 0; i < 2; ++i) {
    if (!outputs[i][0])
      continue;
    const FileIdentity *expected = i == 0 ? &d->file_identity :
        metadata.has_companion_identity ? &metadata.companion_identity : NULL;
    held[i] = file_download_guard_output(outputs[i], expected, &identities[i]);
    if (held[i] == INVALID_FILE_HANDLE && !failure) {
      DWORD error = GetLastError();
      if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
        failure = "Scanner output is missing";
      else if (error == ERROR_SHARING_VIOLATION)
        failure = "Scanner output is locked";
      else
        failure = "Scanner could not open the output";
    }
  }
#endif
  int result = 0;
  int scanner_timeout = 120;
#if defined(_WIN32) && defined(CDM_ENABLE_TEST_FAILPOINTS)
  if (getenv("CDM_TEST_SHORT_SCANNER_TIMEOUT"))
    scanner_timeout = 2;
#endif
  for (size_t i = 0; i < 2 && !failure && result == 0; ++i) {
    if (outputs[i][0])
      result = spawn_scanner(config.scanner_command, config.scanner_args,
                             outputs[i], &d->cancel_requested,
                             &d->pause_requested, scanner_timeout);
  }
#ifdef _WIN32
  bool verified[] = {held[0] != INVALID_FILE_HANDLE, held[1] != INVALID_FILE_HANDLE};
  file_close(held[0]);
  file_close(held[1]);
#endif
  if (result == -2 || atomic_load(&d->cancel_requested) ||
      atomic_load(&d->pause_requested))
    return -1;
  if (!failure && result == 0)
    return 0;
  if (!failure)
    failure = result == 124 ? "Scanner timed out" :
              result < 0 ? "Scanner could not be started" : "Blocked by scanner";
  LOG_WARN("Download %u: %s (scanner exit %d)", d->id, failure, result);
#ifdef _WIN32
  if (d->media_pending_scan && db_record_media_scan_failure(d->id, failure) != 0)
    LOG_ERROR("Download %u: could not persist media scanner rejection", d->id);
#endif

  for (size_t i = 0; i < 2; ++i) {
    if (!outputs[i][0])
      continue;
    char moved[sizeof(primary)];
    QuarantineUpdate update = {d, primary, companion, i == 0};
#ifdef _WIN32
    if (!verified[i])
      continue;
    int quarantine = file_download_quarantine_commit(outputs[i], &identities[i],
        moved, sizeof(moved), persist_quarantine_path, &update);
    if (quarantine) {
      DWORD error = GetLastError();
      if (quarantine == -2) {
        /* A competing file prevented rollback, so retain the new path. */
        if (!persist_quarantine_path(moved, &update)) {
          snprintf(outputs[i], sizeof(primary), "%s", moved);
          if (i == 0) {
            dm_mutex_lock(mutex);
            snprintf(d->dest_path, sizeof(d->dest_path), "%s", moved);
            dm_mutex_unlock(mutex);
          }
          failure = "Could not persist scanner quarantine paths";
        }
      } else if (error == ERROR_SHARING_VIOLATION) {
        failure = "Quarantine failed because the output is locked";
      } else {
        failure = "Could not quarantine scanner output";
      }
      LOG_ERROR("Download %u: %s (Windows error %lu)", d->id, failure, error);
    }
#else
    if (engine_quarantine_output(outputs[i], moved, sizeof(moved)) != 0) {
      LOG_ERROR("Download %u: could not quarantine output %zu", d->id, i + 1);
      continue;
    }
    if (!persist_quarantine_path(moved, &update)) {
      LOG_ERROR("Download %u: could not persist quarantine paths", d->id);
      failure = "Could not persist scanner quarantine paths";
    }
#endif
  }
  queue_manager_set_site_error(d->id, failure);
  return -6;
}

static int finalize_download(struct Download *d, uint64_t size,
                             const char *sha256) {
#ifdef _WIN32
  return engine_finalize_owned(d->dest_path, size, sha256, &d->file_identity);
#else
  return engine_finalize(d->dest_path, size, sha256);
#endif
}

#ifdef _WIN32
static int recover_media_outputs(struct Download *d, bool *handled) {
  DbOwnedMedia output;
  int recovered = media_recover_publication(d->id, &output);
  *handled = recovered != 0;
  if (recovered == 0)
    return 0;
  if (recovered < 0) {
    queue_manager_set_site_error(d->id, "Cannot recover media publication safely");
    return -4;
  }
  if (d->media_kind == DOWNLOAD_MEDIA_HLS || d->media_kind == DOWNLOAD_MEDIA_DASH) {
    DbMediaPublication publication;
    if (db_load_media_publication(d->id, &publication) == 1)
      media_discard_job_assets(d->id, publication.reservation,
                               &publication.reservation_identity);
  }
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  memcpy(d->dest_path, output.path, sizeof(d->dest_path));
  d->file_identity = output.primary_identity;
  d->has_file_identity = true;
  d->media_pending_scan = true;
  d->total_size = output.size;
  atomic_store(&d->bytes_downloaded, output.size);
  dm_mutex_unlock(mutex);
  if (output.scan_error[0]) {
    queue_manager_set_site_error(d->id, output.scan_error);
    return -6;
  }
  return scan_published_outputs(d);
}
#endif

static int engine_run_download_impl(struct Download *d) {
  atomic_store(&d->finishing, false);
  const RequestOptions *request = d->request;
  bool youtube = d->media_kind == DOWNLOAD_MEDIA_VIDEO && d->site_format_id[0];
  /* Existing databases may contain jobs from the retired external site tool. */
  if (d->site_grab) return -8;
#ifdef _WIN32
  if (d->media_kind != DOWNLOAD_MEDIA_NONE) {
    bool handled;
    int result = recover_media_outputs(d, &handled);
    if (handled)
      return result;
  }
#endif
  if (d->requires_browser_context && (!request || !request->browser_context))
    return -5;
#ifdef CDM_WINDOWS_LIFECYCLE
  bool adaptive = d->media_kind == DOWNLOAD_MEDIA_HLS ||
                  d->media_kind == DOWNLOAD_MEDIA_DASH || youtube;
  if ((adaptive || d->reserved_file || d->chunk_count > 0) && !d->has_file_identity) {
    queue_manager_set_site_error(d->id, "Cannot verify ownership of the partial file");
    return -4;
  }
  uint64_t current_size = 0;
  if (d->has_file_identity &&
      !file_download_size_owned(d->dest_path, &d->file_identity, &current_size)) {
    bool missing = GetLastError() == ERROR_FILE_NOT_FOUND;
    queue_manager_set_site_error(d->id, missing ? "Partial file is missing"
                                              : "Cannot verify ownership of the partial file");
    return -4;
  }
  if (adaptive && (!d->reserved_file || current_size != 0))
    return -3;
#endif
  if (d->media_kind == DOWNLOAD_MEDIA_HLS) {
    int rc = hls_run_download(d);
    return rc == 0 ? scan_published_outputs(d) : rc;
  }
  if (d->media_kind == DOWNLOAD_MEDIA_DASH) {
    int rc = dash_run_download(d);
    return rc == 0 ? scan_published_outputs(d) : rc;
  }
  if (youtube) {
    int rc = youtube_run_download(d);
    return rc == 0 ? scan_published_outputs(d) : rc;
  }

#ifndef CDM_WINDOWS_LIFECYCLE
  if (d->chunk_count > 0 && access(d->dest_path, F_OK) != 0 &&
      errno == ENOENT) {
    LOG_ERROR("Resume file for download %u is missing: %s", d->id,
              d->dest_path);
    clear_resume_state(d, false);
    return -4;
  }
#endif

  LOG_INFO("Starting download %u", d->id);

  if (request && request->expected_sha256[0])
    LOG_INFO("Download %u will verify SHA-256: %s", d->id,
             request->expected_sha256);

  if (!is_valid_url(d->url)) {
    LOG_ERROR("Invalid URL scheme for download %u (http/https required)", d->id);
    return -1;
  }

  RequestContext req_ctx = {
      .cookie = request && request->cookie[0] ? request->cookie : NULL,
      .referrer = request && request->referrer[0] ? request->referrer : NULL,
      .extra_headers = request && request->extra_headers[0]
                 ? request->extra_headers
                 : NULL,
      .auth_user = request && request->auth_user[0] ? request->auth_user : NULL,
      .auth_password = request && request->auth_password[0]
                           ? request->auth_password
                           : NULL,
      .user_agent = request && request->user_agent[0] ? request->user_agent : NULL,
      .sensitive = request && request->browser_context,
  };

  FileInfo info;
  if (curl_client_head_interruptible(d->url, &req_ctx, &info,
                                    &d->cancel_requested, &d->pause_requested) != 0) {
    if (!atomic_load(&d->cancel_requested) && !atomic_load(&d->pause_requested))
      LOG_ERROR("Metadata probe failed for download %u", d->id);
    return -1;
  }
#ifdef _WIN32
  if (info.total_size > INT64_MAX) {
    queue_manager_set_site_error(d->id, "HTTP response size exceeds supported file offsets");
    return -4;
  }
#endif
  req_ctx.required_range_total = info.total_size;

  if (resolve_auto_filename(d, &info) != 0)
    return -1;

  /* Keep the validator that belongs to the bytes already on disk. The
   * probe may discover newer metadata, which must not validate old chunks. */
  char if_range[sizeof(d->etag)];
  if_range[0] = '\0';
  if (d->chunk_count > 0) {
    const char *validator = d->etag[0] && strncmp(d->etag, "W/", 2) != 0
                                ? d->etag
                                : d->last_modified;
    snprintf(if_range, sizeof(if_range), "%s", validator);
  }

  bool validator_changed =
      d->chunk_count > 0 &&
      ((d->etag[0] && strcmp(d->etag, info.etag) != 0) ||
       (d->last_modified[0] &&
        strcmp(d->last_modified, info.last_modified) != 0));
  if (validator_changed) {
    LOG_INFO("Download %u: validator changed; restarting from byte zero", d->id);
    if (clear_resume_state(d,
#ifdef _WIN32
                          false
#else
                          true
#endif
                           ) != 0)
      return -1;
  }

  if (strcmp(d->etag, info.etag) != 0 ||
      strcmp(d->last_modified, info.last_modified) != 0) {
    dm_mutex_t *mutex = (dm_mutex_t *)queue_manager_get_mutex();
    dm_mutex_lock(mutex);
    int saved = db_update_validators(d->id, info.etag, info.last_modified);
    if (saved == 0) {
      snprintf(d->etag, sizeof(d->etag), "%s", info.etag);
      snprintf(d->last_modified, sizeof(d->last_modified), "%s",
               info.last_modified);
    }
    dm_mutex_unlock(mutex);
    if (saved != 0)
      return -1;
  }

  LOG_INFO("Size: %llu bytes, Ranges: %s",
           (unsigned long long)info.total_size,
           info.supports_ranges ? "yes" : "no");

  /* --- Determine whether we are resuming and sanity‑check state --- */
  bool resuming = (d->chunk_count > 0);

#ifdef _WIN32
  uint64_t received = 0;
  if (resuming &&
      (!valid_checkpoint(d, info.total_size, current_size, &received) ||
       !info.supports_ranges || (received && !if_range[0]))) {
    LOG_INFO("Download %u: restarting from byte zero", d->id);
    if (clear_resume_state(d, false) != 0)
      return -1;
    resuming = false;
    received = 0;
  }
  DiskSpace disk;
  if (info.total_size > received && d->has_file_identity &&
      (resuming || current_size == 0) &&
      diskspace_get(d->dest_path, &disk) &&
      disk.free_bytes < info.total_size - received) {
    report_disk_full(d);
    return -1;
  }
#else
  if (resuming) {
    uint64_t on_disk = file_get_size(d->dest_path);
    bool stale = (d->total_size != 0 && info.total_size != d->total_size);
    bool impossible = on_disk > info.total_size;
    if (stale || impossible) {
      LOG_ERROR("Resume data for download %u is stale (size mismatch), "
                "restarting from scratch",
                d->id);
      if (clear_resume_state(d, true) != 0)
        return -1;
      resuming = false;
    }
  }
#endif

  if (resuming && if_range[0])
    req_ctx.if_range = if_range;

  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  d->total_size = info.total_size;
  int saved_size = db_update_total_size(d->id, info.total_size);
  dm_mutex_unlock(mutex);
  if (!checkpoint_saved(saved_size))
    return -1;

  /* --- Build the list of ranges to fetch --- */
  Range ranges[MAX_WORKERS];
  int n_ranges = 0;
  int chunk_slot_for_range[MAX_WORKERS];

  if (resuming) {
    atomic_store(&d->bytes_downloaded, 0);
    for (int i = 0; i < d->chunk_count && n_ranges < MAX_WORKERS; i++) {
      DownloadChunk *c = &d->chunks[i];
      if (chunk_is_complete(c)) {
        atomic_fetch_add(&d->bytes_downloaded,
                         c->range_end - c->range_start + 1);
        atomic_store(&d->chunk_live_bytes[i], c->bytes_done);
        continue;
      }
      bool force_whole_file = (!info.supports_ranges && c->range_start == 0 &&
                               c->range_end == info.total_size - 1);

      ranges[n_ranges].start = c->range_start;
      ranges[n_ranges].end = c->range_end;
      ranges[n_ranges].whole_file = force_whole_file;
      ranges[n_ranges].unknown_size = false;
      ranges[n_ranges].resume_offset = force_whole_file ? 0 : c->bytes_done;

      if (!force_whole_file)
        atomic_fetch_add(&d->bytes_downloaded, c->bytes_done);
      atomic_store(&d->chunk_live_bytes[i], c->bytes_done);
      chunk_slot_for_range[n_ranges] = i;
      n_ranges++;
    }
    LOG_INFO("Resuming download %u: %d of %d range(s) remaining", d->id,
             n_ranges, d->chunk_count);

    if (n_ranges == 0) {
      atomic_store(&d->finishing, true);
      if (finalize_download(d, info.total_size,
                          request ? request->expected_sha256 : NULL) != 0) {
        clear_resume_state(d, true);
        return -2;
      }
      LOG_INFO("Transfer finished: %s", d->dest_path);
      return scan_published_outputs(d);
    }
  } else {
    DownloadManagerConfig config;
    config_get(&config);
    int n_workers = choose_worker_count(info.total_size,
                                        config.max_connections_per_download);
    if (!info.supports_ranges)
      n_workers = 1;

    if (info.total_size > 0 && info.supports_ranges) {
      n_ranges = segmenter_plan(info.total_size, n_workers, ranges);
    } else {
      n_ranges = 1;
      ranges[0].start = 0;
      ranges[0].end = (info.total_size > 0) ? (info.total_size - 1) : 0;
      ranges[0].resume_offset = 0;
      ranges[0].whole_file = true;
      ranges[0].unknown_size = info.total_size == 0;
    }

    LOG_INFO("Using %d worker(s)", n_ranges);

#ifdef _WIN32
    int prealloc_rc = allocate_owned_output(d, info.total_size);
#else
    int prealloc_rc = d->reserved_file && access(d->dest_path, F_OK) == 0
                          ? file_preallocate_reserved(d->dest_path,
                                                     info.total_size)
                          : file_preallocate(d->dest_path, info.total_size);
#endif
    if (prealloc_rc == -2) {
      LOG_ERROR("Destination already exists, not retrying: %s", d->dest_path);
      return -3; // non-retryable, distinct from -2 (checksum/verification)
    }
    if (prealloc_rc != 0) {
      LOG_ERROR("Failed to create output file: %s", d->dest_path);
      return -1;
    }

    /* Persist the fresh plan so a later resume can pick it up. */
    dm_mutex_lock(mutex);
    if (!checkpoint_saved(db_delete_chunks(d->id))) {
      dm_mutex_unlock(mutex);
      return -1;
    }
    d->chunk_count = 0;
    for (int i = 0; i < n_ranges && i < QM_MAX_CHUNKS; i++) {
      if (!checkpoint_saved(db_insert_chunk(d->id, ranges[i].start, ranges[i].end))) {
        db_delete_chunks(d->id);
        d->chunk_count = 0;
        dm_mutex_unlock(mutex);
        return -1;
      }
      d->chunks[i] = (DownloadChunk){ranges[i].start, ranges[i].end, 0};
      d->chunk_count++;
      atomic_store(&d->chunk_live_bytes[i], 0);
      chunk_slot_for_range[i] = i;
    }

    atomic_store(&d->bytes_downloaded, 0);
    dm_mutex_unlock(mutex);
  }

  /* --- Run the worker pool (optionally with rebalancing) --- */
  _Atomic uint64_t *chunk_progress_slots[MAX_WORKERS];
  for (int i = 0; i < n_ranges; i++)
    chunk_progress_slots[i] = &d->chunk_live_bytes[chunk_slot_for_range[i]];

  uint64_t speed_limit = request ? request->speed_limit_bps : 0;

  SplitCallbackCtx split_ctx = {.d = d, .progress_slots = chunk_progress_slots};
  RebalancePool *pool = NULL;
  if (n_ranges > 1) {
    pool = rebalance_pool_create(ranges, n_ranges, chunk_progress_slots,
                                 1024ULL * 1024ULL, /* 1 MB steal threshold */
                                 on_rebalance_split, lock_rebalance_mutation,
                                 unlock_rebalance_mutation, &split_ctx);
  }

  WorkerPoolResult result = worker_pool_run(
      d->url, ranges, n_ranges, d->dest_path,
#ifdef _WIN32
      &d->file_identity,
#endif
      &d->bytes_downloaded,
      &d->cancel_requested, &d->pause_requested, chunk_progress_slots,
      speed_limit, &req_ctx, pool, d->id);

  /* Flush per‑chunk progress to DB regardless of outcome. */
  dm_mutex_lock(mutex);
  bool saved_progress = !result.checkpoint_failed;
  for (int i = 0; i < d->chunk_count; i++) {
    uint64_t bytes = atomic_load(&d->chunk_live_bytes[i]);
    if (!result.checkpoint_failed &&
        checkpoint_saved(db_update_chunk_progress(d->id, d->chunks[i].range_start, bytes)))
      d->chunks[i].bytes_done = bytes;
    else {
      atomic_store(&d->chunk_live_bytes[i], d->chunks[i].bytes_done);
      saved_progress = false;
    }
  }
  dm_mutex_unlock(mutex);

  rebalance_pool_destroy(pool);
  pool = NULL;

  bool user_stopped =
      atomic_load(&d->cancel_requested) || atomic_load(&d->pause_requested);

  if (result.output_error || !saved_progress) {
#ifdef _WIN32
    if (result.disk_full)
      report_disk_full(d);
#endif
    return -1;
  }

  if (result.range_invalidated && !user_stopped) {
    LOG_INFO("Download %u: origin rejected resume validator; restarting", d->id);
    if (clear_resume_state(d,
#ifdef _WIN32
                          false
#else
                          true
#endif
                           ) != 0)
      return -1;
    return engine_run_download_impl(d);
  }

  /* --- Fallback: single‑connection retry if parallel failed --- */
  bool tried_single_fallback = false;
  if (!result.all_succeeded && (n_ranges > 1 || result.range_rejected) &&
      !user_stopped) {
    LOG_ERROR(
        "Parallel download failed, retrying with a single connection...");
    tried_single_fallback = true;
    dm_mutex_lock(mutex);
    if (!checkpoint_saved(db_delete_chunks(d->id))) {
      dm_mutex_unlock(mutex);
      return -1;
    }
    memset(d->chunks, 0, sizeof(d->chunks));
    d->chunk_count = 0;
    d->progress = 0.0f;
    atomic_store(&d->bytes_downloaded, 0);
    for (int i = 0; i < QM_MAX_CHUNKS; i++)
      atomic_store(&d->chunk_live_bytes[i], 0);
    dm_mutex_unlock(mutex);
#ifdef _WIN32
    if (allocate_owned_output(d, info.total_size) != 0)
      return -1;
#endif
    Range single_range = {
        .start = 0,
        .end = info.total_size ? info.total_size - 1 : 0,
        .resume_offset = 0,
        .whole_file = true,
        .unknown_size = info.total_size == 0};
    result =
        worker_pool_run(d->url, &single_range, 1, d->dest_path,
#ifdef _WIN32
                        &d->file_identity,
#endif
                        &d->bytes_downloaded, &d->cancel_requested,
                        &d->pause_requested, NULL, speed_limit, &req_ctx, NULL,
                        d->id);
  }

  if (!result.all_succeeded) {
#ifdef _WIN32
    if (result.disk_full)
      report_disk_full(d);
#else
    if (tried_single_fallback && d->dest_path[0] != '\0')
      remove_partial_file(d);
#endif
    if (user_stopped) {
      LOG_WARN("Download %u %s by user", d->id,
               atomic_load(&d->cancel_requested) ? "canceled" : "paused");
    } else if (tried_single_fallback) {
      LOG_ERROR("Single-connection fallback failed; download %u will restart "
                "from scratch\n", d->id);
    } else {
      LOG_ERROR("One or more workers failed — resume data retained "
                "for download %u",
                d->id);
    }
    return -1;
  }

  LOG_INFO("Downloaded %llu bytes",
           (unsigned long long)result.total_bytes_downloaded);

  atomic_store(&d->finishing, true);
  if (finalize_download(d, info.total_size,
                      request ? request->expected_sha256 : NULL) != 0) {
    clear_resume_state(d, true);
    return -2;
  }

  LOG_INFO("Transfer finished: %s", d->dest_path);
  return scan_published_outputs(d);
}

int engine_run_download(struct Download *d) {
  if (!d)
    return -1;
  char download_context[16];
  snprintf(download_context, sizeof(download_context), "%u", d->id);
  log_context_set("download", download_context);
  int result = engine_run_download_impl(d);
  log_context_clear();
  return result;
}
