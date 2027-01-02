// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "engine_runner.h"

#include "../core/queue_manager.h"
#include "../persistence/db.h"
#include "../platform/curl_client.h"
#include "../platform/file_io.h"
#include "../platform/ipc_socket.h"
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
#include "http_download.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

static bool is_valid_url(const char *url) {
  return (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0);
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
    if (!path_make_unique_available(requested, d->dest_path, resolved, size,
                                    db_destination_exists))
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
  if (d->chunk_count > 0)
    return 0;

  char old_path[sizeof(d->dest_path)];
  memcpy(old_path, d->dest_path, sizeof(old_path));
  char resolved[sizeof(d->dest_path)];
  memcpy(resolved, old_path, sizeof(resolved));
  char from_header[512];
  bool header_name = atomic_load(&d->auto_filename) && path_filename_from_disposition(
      info->content_disposition, from_header, sizeof(from_header));
#ifdef _WIN32
  FileIdentity old_identity = d->file_identity;
  FileIdentity new_identity = {0};
#endif

  uint32_t assigned_category = 0;
  bool manual_category = false, auto_route = false;
  Category category = {0};
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  const char *filename = path_last_component(old_path);
  const char *name = header_name ? from_header : filename;
  if (db_category_preferences(d->id, &assigned_category, &manual_category, &auto_route) == 0) {
    category_resolve(name, info->content_type, manual_category ? assigned_category : 0,
                     &category);
    if (category.id == 1 && assigned_category > 1)
      category_resolve(name, NULL, assigned_category, &category);
  }

  int result = 0;
  if (filename != old_path) {
    char directory[sizeof(old_path)];
    size_t length = (size_t)(filename - old_path);
    memcpy(directory, old_path, length);
    directory[length] = '\0';
    char requested[sizeof(old_path)];
    bool routing = auto_route && category.default_dir[0];
    if (routing && !category_destination(old_path, name, &category,
                                         requested, sizeof(requested))) {
      dm_mutex_unlock(mutex);
      queue_manager_set_site_error(d->id, "Could not open the category download folder");
      return -1;
    }
    if ((routing || path_join(directory, name, requested, sizeof(requested))) &&
        strcmp(requested, old_path) != 0) {
#ifdef _WIN32
      result = reserve_auto_destination(d, requested, resolved, sizeof(resolved),
                                        &new_identity);
#else
      bool linked = false;
      for (int attempt = 0; attempt < 1000000; attempt++) {
        if (!path_make_unique_available(requested, old_path, resolved,
                                        sizeof(resolved), db_destination_exists))
          break;
        if (!d->reserved_file || strcmp(resolved, old_path) == 0 ||
            link(old_path, resolved) == 0) {
          linked = true;
          break;
        }
        if (errno != EEXIST)
          break;
      }
      if (!linked)
        result = -1;
#endif
    }
  }

  if (result != 0) {
    dm_mutex_unlock(mutex);
    return -1;
  }
  bool moved = strcmp(old_path, resolved) != 0;
  const FileIdentity *identity = NULL;
#ifdef _WIN32
  if (moved && d->reserved_file)
    identity = &new_identity;
#endif
  int persisted = db_finish_auto_destination(d->id, resolved, category.id, identity);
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
  if (queue_manager_remove_owned_output(d) != 0)
    LOG_WARN("Could not remove owned output for download %u", d->id);
}

static bool checkpoint_saved(const Download *d, int result) {
#ifdef _WIN32
  (void)d;
  return result == 0;
#else
  return d->id == 0 || result == 0;
#endif
}

/**
 * Discard all chunk state for a download.  If `also_delete_file` is true
 * the destination file is removed from disk.
 */
static int clear_resume_state(struct Download *d, bool also_delete_file) {
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  if (!checkpoint_saved(d, db_delete_chunks(d->id))) {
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
  return checkpoint_saved(d, saved) ? 0 : -1;
}

static void report_disk_full(struct Download *d) {
  queue_manager_set_site_error(d->id, "Insufficient disk space");
  LOG_WARN("Insufficient disk space for download %u", d->id);
}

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

#ifndef _WIN32
static int verify_posix_output(Download *d, FileHandle file, bool created) {
  FileIdentity actual, saved;
  if (!file_handle_identity(file, &actual))
    return -1;
  int found = !created && d->id ? db_get_posix_output(d->id, &saved) : 0;
  if (found < 0)
    return -1;
  if (found > 0 && (saved.inode != actual.inode || saved.device != actual.device))
    return -3;
  uint64_t size;
  if (!file_handle_size(file, &size))
    return -1;
  /* Existing installations lack the identity. Only accept an empty
   * reservation or a file with a plausible legacy transfer checkpoint. */
  if (!found && size && (!d->chunk_count || size > d->total_size))
    return -3;
  if (!found && d->id && db_set_posix_output(d->id, &actual) != 0)
    return -1;
  d->file_identity = actual;
  d->has_file_identity = true;
  return 0;
}
#endif

static bool load_http_identity(const Download *d, FileIdentity *identity) {
  if (d->has_file_identity) {
    *identity = d->file_identity;
    return true;
  }
#ifndef _WIN32
  return db_get_posix_output(d->id, identity) == 1;
#else
  return false;
#endif
}

static bool set_http_output(Download *d, int state) {
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  bool saved = checkpoint_saved(d, db_set_http_output(d->id, state));
  if (saved)
    d->http_output = state;
  dm_mutex_unlock(mutex);
  return saved;
}

static FileHandle open_http_file(const char *path, const FileIdentity *identity) {
#ifdef _WIN32
  return file_download_open_owned(path, identity);
#else
  FileHandle file = file_open_rw(path);
  FileIdentity actual;
  if (file != INVALID_FILE_HANDLE &&
      (!file_handle_identity(file, &actual) || actual.device != identity->device ||
       actual.inode != identity->inode)) {
    file_close(file);
    return INVALID_FILE_HANDLE;
  }
  return file;
#endif
}

static int stage_http_output(Download *d, char *partial, FileIdentity *identity) {
  if (!file_download_partial_path(d->dest_path, d->id, partial, sizeof(d->dest_path)))
    return -1;

  if (d->http_output == HTTP_OUTPUT_DIRECT) {
#ifdef _WIN32
    if (!d->has_file_identity) {
      int result = file_download_reserve(d->dest_path, 0, &d->file_identity);
      if (result != 0)
        return result == -2 ? -3 : -1;
      if (db_set_owned_output(d->id, d->dest_path, &d->file_identity) != 0) {
        (void)file_download_remove_owned(d->dest_path, &d->file_identity);
        return -1;
      }
      d->has_file_identity = true;
      d->reserved_file = true;
    }
#else
    bool created = !d->chunk_count &&
                   (!d->reserved_file || !file_path_exists(d->dest_path));
    if (created) {
      int result = file_preallocate(d->dest_path, 0);
      if (result != 0)
        return result == -2 ? -3 : -1;
    }
    FileHandle reservation = file_open_rw(d->dest_path);
    if (reservation == INVALID_FILE_HANDLE)
      return -4;
    int verified = verify_posix_output(d, reservation, created);
    file_close(reservation);
    if (verified != 0)
      return verified;
    d->reserved_file = true;
#endif
    /* Persist the identity and intent before moving the queue reservation. */
    if (!set_http_output(d, HTTP_OUTPUT_STAGED))
      return -1;
  }

  if (!load_http_identity(d, identity))
    return -4;
  int status = file_download_owned_status(partial, identity, NULL);
  if (status < 0)
    return -3;
  if (!status && file_download_move_owned(d->dest_path, partial, identity) != 0)
    return -3;
  return 0;
}

static int prepare_http_output(Download *d, const FileInfo *info, FileHandle *out) {
  if (d->http_output == HTTP_OUTPUT_DIRECT) {
    if (resolve_auto_filename(d, info) != 0)
      return -1;
    if (d->id)
      ipc_broadcast_status(d->id, "Downloading", 0);
  }

  char partial[sizeof(d->dest_path)];
  FileIdentity identity;
  int staged = stage_http_output(d, partial, &identity);
  if (staged != 0)
    return staged;

  FileHandle file = open_http_file(partial, &identity);
  if (file == INVALID_FILE_HANDLE)
    return -4;
  if (!checkpoint_saved(d, db_delete_chunks(d->id)) || !file_handle_resize(file, 0)) {
    file_close(file);
    return -1;
  }

  DiskSpace disk;
  bool disk_full = info->total_size && diskspace_get(partial, &disk) &&
                   disk.free_bytes < info->total_size;
  if (disk_full || !file_handle_preallocate(file, info->total_size)) {
#ifdef _WIN32
    disk_full |= file_download_disk_full();
#else
    disk_full |= errno == ENOSPC || errno == EDQUOT;
#endif
    file_close(file);
    if (disk_full)
      report_disk_full(d);
    return -1;
  }
  if (!checkpoint_saved(d, db_update_total_size(d->id, info->total_size)) ||
      (d->id && db_update_http_validators(d->id, info->etag, info->last_modified,
                                            info->strong_last_modified) != 0)) {
    file_close(file);
    return -1;
  }
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  d->total_size = info->total_size;
  d->reserved_file = true;
  d->chunk_count = 0;
  d->progress = 0;
  atomic_store(&d->bytes_downloaded, 0);
  snprintf(d->etag, sizeof(d->etag), "%s", info->etag);
  snprintf(d->last_modified, sizeof(d->last_modified), "%s", info->last_modified);
  dm_mutex_unlock(mutex);
  *out = file;
  return 0;
}

static int open_http_resume(Download *d, FileHandle *file, ByteInterval **complete,
                            size_t *count) {
  if (!d->chunk_count)
    return 0;
  if (!d->total_size || d->total_size > INT64_MAX ||
      !http_download_validator(d->etag, d->last_modified,
                               !d->etag[0] && db_http_has_strong_date(d->id))[0])
    return d->verified_address ? ENGINE_ADDRESS_EXPIRED : 0;
  char partial[sizeof(d->dest_path)];
  FileIdentity identity;
  int staged = stage_http_output(d, partial, &identity);
  if (staged != 0)
    return staged;
  *file = open_http_file(partial, &identity);
  if (*file == INVALID_FILE_HANDLE)
    return -4;

  uint64_t size;
  int loaded = file_handle_size(*file, &size) &&
#ifdef _WIN32
               size == d->total_size
#else
               size <= d->total_size
#endif
                   ? db_load_intervals(d->id, d->total_size, size, complete, count)
                   : 1;
  if (loaded == 0 && *count) {
#ifdef _WIN32
    uint64_t received = 0;
    for (size_t i = 0; i < *count; i++)
      received += (*complete)[i].end - (*complete)[i].start;
    uint64_t allocated = file_handle_allocated_size(*file);
    uint64_t available = allocated > received ? allocated : received;
    DiskSpace disk;
    if (d->total_size > available && diskspace_get(partial, &disk) &&
        disk.free_bytes < d->total_size - available) {
      report_disk_full(d);
      loaded = -1;
    }
#else
    if ((size != d->total_size || file_handle_allocated_size(*file) < d->total_size) &&
        !file_handle_preallocate(*file, d->total_size))
      loaded = -1;
    else if (!d->reserved_file) {
      dm_mutex_t *mutex = queue_manager_get_mutex();
      dm_mutex_lock(mutex);
      d->reserved_file = true;
      dm_mutex_unlock(mutex);
    }
#endif
    if (loaded == 0)
      return 0;
  }
  free(*complete);
  *complete = NULL;
  *count = 0;
  file_close(*file);
  *file = INVALID_FILE_HANDLE;
  return loaded < 0 ? -1 : d->verified_address ? -4 : 0;
}

static int publish_http_output(Download *d) {
  char partial[sizeof(d->dest_path)];
  FileIdentity identity;
  if (!load_http_identity(d, &identity) ||
      !file_download_partial_path(d->dest_path, d->id, partial, sizeof(partial)))
    return -4;
  if (engine_publish_http(partial, d->dest_path, &identity, d->total_size) != 0)
    return -3;
  LOG_INFO("Transfer finished: %s", d->dest_path);
  return scan_published_outputs(d);
}

static int engine_run_download_impl(struct Download *d) {
  atomic_store(&d->finishing, false);
  if (d->strict_stream && d->media_kind != DOWNLOAD_MEDIA_HLS && d->media_kind != DOWNLOAD_MEDIA_DASH)
    return -9;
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
  if (d->http_output == HTTP_OUTPUT_READY) {
    atomic_store(&d->finishing, true);
    return publish_http_output(d);
  }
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
  if (d->http_output == HTTP_OUTPUT_DIRECT && d->has_file_identity &&
      !file_download_size_owned(d->dest_path, &d->file_identity, &current_size)) {
    bool missing = GetLastError() == ERROR_FILE_NOT_FOUND;
    queue_manager_set_site_error(d->id, missing ? "Partial file is missing"
                                              : "Cannot verify ownership of the partial file");
    return -4;
  }
  if (adaptive && (!d->reserved_file || current_size != 0))
    return -3;
#endif
  if (d->media_kind == DOWNLOAD_MEDIA_HLS || d->media_kind == DOWNLOAD_MEDIA_DASH) {
    int rc = d->media_kind == DOWNLOAD_MEDIA_HLS ? hls_run_download(d) : dash_run_download(d);
    if (rc == 0 || rc == ENGINE_PARTIAL_CAPTURE) {
      int scanned = scan_published_outputs(d);
      if (scanned != 0)
        return scanned;
    }
    return rc;
  }
  if (youtube) {
    int rc = youtube_run_download(d);
    return rc == 0 ? scan_published_outputs(d) : rc;
  }

#ifndef CDM_WINDOWS_LIFECYCLE
  if (d->http_output == HTTP_OUTPUT_DIRECT && d->chunk_count > 0 && access(d->dest_path, F_OK) != 0 &&
      errno == ENOENT) {
    LOG_ERROR("Resume file for download %u is missing: %s", d->id,
              d->dest_path);
    clear_resume_state(d, false);
    return -4;
  }
#endif

  LOG_INFO("Starting download %u", d->id);

  if (request && request->expected_sha256[0])
    LOG_INFO("Download %u will verify checksum: %s", d->id,
             request->expected_sha256);

  if (!is_valid_url(d->url)) {
    LOG_ERROR("Invalid URL scheme for download %u (http/https required)", d->id);
    return -1;
  }

  RequestContext req_ctx = {
      .trusted_sha256 = request && strlen(request->expected_sha256) == 64,
      .cookie = request && request->cookie[0] ? request->cookie : NULL,
      .referrer = request && request->referrer[0] ? request->referrer : NULL,
      .extra_headers = request && request->extra_headers[0]
                 ? request->extra_headers
                 : NULL,
      .auth_user = request && request->auth_user[0] ? request->auth_user : NULL,
      .negotiated_auth = request && request->negotiated_auth,
      .auth_password = request && request->auth_password[0]
                           ? request->auth_password
                           : NULL,
      .user_agent = request && request->user_agent[0] ? request->user_agent : NULL,
      .sensitive = request && (request->browser_context ||
          (d->verified_address && (request->extra_headers[0] || request->referrer[0]))),
  };

  for (;;) {
    FileHandle file = INVALID_FILE_HANDLE;
    ByteInterval *complete = NULL;
    size_t count = 0;
    int result = open_http_resume(d, &file, &complete, &count);
    if (result != 0)
      return result;
    result = http_download_run(d, &req_ctx, file, complete, count, prepare_http_output);
    if (result != 0)
      return result;

    uint64_t received = atomic_load(&d->bytes_downloaded);
    uint64_t expected = d->total_size ? d->total_size : received;
    if (received != expected)
      return -1;
    if (d->total_size != expected) {
      if (!checkpoint_saved(d, db_update_total_size(d->id, expected)))
        return -1;
      dm_mutex_t *mutex = queue_manager_get_mutex();
      dm_mutex_lock(mutex);
      d->total_size = expected;
      dm_mutex_unlock(mutex);
    }

    atomic_store(&d->finishing, true);
    char partial[sizeof(d->dest_path)];
    FileIdentity identity;
    if (!load_http_identity(d, &identity) ||
        !file_download_partial_path(d->dest_path, d->id, partial, sizeof(partial)))
      return -4;
    int verification = engine_verify_http(partial, &identity, expected,
                                          request ? request->expected_sha256 : NULL);
    if (verification != 0) {
      if (verification == ENGINE_DIGEST_MISMATCH && !req_ctx.primary_only &&
          req_ctx.trusted_sha256 && d->http_mirror_assembly) {
        if (db_mirror_status(d->id, NULL, "failed", "SHA-256 verification failed") != 0 ||
            clear_resume_state(d, false) != 0)
          return -2;
        /* prepare_http_output truncates the identity-checked temporary file. */
        d->http_mirror_assembly = false;
        req_ctx.primary_only = true;
        atomic_store(&d->finishing, false);
        continue;
      }
      clear_resume_state(d, true);
      return -2;
    }
    if (!set_http_output(d, HTTP_OUTPUT_READY))
      return -1;
    return publish_http_output(d);
  }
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
