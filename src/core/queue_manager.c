// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "queue_manager.h"
#include "../engine/hls.h"
#include "../engine/http_download.h"
#include "../engine/dash.h"
#include "../engine/media_assets.h"
#include "../engine/media_publication.h"
#include "scheduler.h"
#include "../persistence/db.h"
#include "../platform/thread.h"
#include "../platform/curl_client.h"
#include "../platform/paths.h"
#include "../platform/file_io.h"
#include "../utils/log.h"
#include "../utils/path.h"
#include "../utils/url.h"

#include <errno.h>
#ifndef CDM_WINDOWS_LIFECYCLE
#include <libgen.h>
#endif
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif
#include <threads.h>
#ifndef CDM_WINDOWS_LIFECYCLE
#include <unistd.h>
#endif

/* Internal state */
static Download *g_head = NULL;
static uint32_t g_next_id = 1;
static dm_mutex_t g_mutex;
static once_flag g_mutex_once = ONCE_FLAG_INIT;

static bool mime_in_list(const char *mime, const char *hints) {
  size_t length = mime ? strcspn(mime, "; \t") : 0;
  if (!length)
    return false;
  for (const char *cursor = hints; *cursor;) {
    const char *end = cursor + strcspn(cursor, ",");
    const char *limit = end;
    while (cursor < limit && (*cursor == ' ' || *cursor == '\t'))
      cursor++;
    while (limit > cursor && (limit[-1] == ' ' || limit[-1] == '\t'))
      limit--;
    size_t size = (size_t)(limit - cursor);
    bool prefix = size > 1 && limit[-1] == '*';
    size_t compared = size - prefix;
    if ((prefix ? length >= compared : length == compared) &&
        strncasecmp(cursor, mime, compared) == 0)
      return true;
    cursor = *end ? end + 1 : end;
  }
  return false;
}

const Category *category_match(const Category *categories, size_t count,
                               const char *name, const char *mime,
                               uint32_t override_id) {
  const Category *fallback = NULL, *extension = NULL, *content = NULL;
  for (size_t i = 0; i < count; i++) {
    const Category *category = &categories[i];
    if (override_id == category->id) {
      extension = category;
      break;
    }
    if (category->id == 1) {
      fallback = category;
      continue;
    }
    /* Explicit legacy extension rules take precedence over built-in defaults. */
    if (path_extension_in_list(name, category->extensions) &&
        (!extension || (!category->mime[0] &&
                       (extension->mime[0] || strlen(category->extensions) > strlen(extension->extensions)))))
      extension = category;
    if (!content && mime_in_list(mime, category->mime))
      content = category;
  }
  if (override_id)
    return extension && extension->id == override_id ? extension : NULL;
  return extension ? extension : content ? content : fallback;
}

bool category_resolve(const char *name, const char *mime, uint32_t override_id,
                      Category *out) {
  Category *categories = NULL;
  size_t count = 0;
  if (!out || db_category_list(&categories, &count) != 0)
    return false;
  const Category *matched = category_match(categories, count, name, mime, override_id);
  bool found = matched != NULL;
  if (found)
    *out = *matched;
  free(categories);
  return found;
}

bool category_for_filename(const char *name, Category *out) {
  return category_resolve(name, NULL, 0, out);
}

static bool request_options_present(const RequestOptions *opts) {
  return opts &&
         (opts->cookie[0] != '\0' || opts->referrer[0] != '\0' ||
          opts->extra_headers[0] != '\0' || opts->expected_sha256[0] != '\0' ||
          opts->speed_limit_bps != 0 || opts->auth_user[0] != '\0' ||
          opts->negotiated_auth || opts->auth_password[0] != '\0' || opts->media_title[0] ||
          opts->media_author[0] || opts->media_cover_base64[0]);
}

static void discard_session(RequestOptions *session) {
  if (!session) return;
  volatile unsigned char *bytes = (volatile unsigned char *)session;
  for (size_t i = 0; i < sizeof(*session); i++) bytes[i] = 0;
  free(session);
}

static void clear_browser_request(Download *download) {
  if (!download->request || !download->request->browser_context)
    return;
  discard_session(download->request);
  download->request = NULL;
}

void queue_manager_discard_media_checkpoint(Download *download) {
  if (download->media_checkpoint)
    download->free_media_checkpoint(download->media_checkpoint);
  download->media_checkpoint = NULL;
}

static void free_download(Download *download) {
  queue_manager_discard_media_checkpoint(download);
#ifndef CDM_WINDOWS_LIFECYCLE
  if (download->media_kind == DOWNLOAD_MEDIA_HLS)
    hls_discard_state(download->dest_path);
  if (download->media_kind == DOWNLOAD_MEDIA_DASH) dash_discard_state(download->dest_path);
#endif
  discard_session(download->pending_media_request);
  clear_browser_request(download);
  curl_head_cache_release(download->head_cache);
  free(download->request);
  free(download);
}

static bool needs_browser_context(const Download *download) {
#ifdef _WIN32
  if (download->media_pending_scan)
    return false;
#endif
  return download->requires_browser_context && !download->request;
}

#ifdef _WIN32
static bool is_safe_dest_path(const char *path) {
  return cdm_path_download_destination_allowed(path);
}
#else
/* Static helpers */

/**
 * Return the filesystem root under which all downloads must reside.
 *
 * Defaults to $HOME; override with DOWNLOADMGR_ROOT.
 */
static const char *get_allowed_root(void) {
  const char *configured = getenv("DOWNLOADMGR_ROOT");
  const char *home = getenv("HOME");
  return configured ? configured : (home ? home : "/tmp");
}

/**
 * Validate that the directory part of `path` resolves (after symlinks and
 * ".." collapsing) to somewhere inside get_allowed_root(), and that the
 * filename component contains no path separators.
 *
 * @return true if the destination is safe to write to
 */
static bool is_safe_dest_path(const char *path) {
  if (!path || path[0] == '\0' || strlen(path) >= 900) {
    LOG_WARN("is_safe_dest_path: rejected (null/empty/too long)");
    return false;
  }

  char dir_buf[1024];
  strncpy(dir_buf, path, sizeof(dir_buf) - 1);
  dir_buf[sizeof(dir_buf) - 1] = '\0';
  char *dir = dirname(dir_buf);

  char temp_dir[1024];
  strncpy(temp_dir, dir, sizeof(temp_dir) - 1);
  temp_dir[sizeof(temp_dir) - 1] = '\0';

  char resolved_dir[PATH_MAX];
  while (realpath(temp_dir, resolved_dir) == NULL) {
    if (errno != ENOENT) {
      LOG_WARN("is_safe_dest_path: rejected — realpath('%s') failed: %s",
               temp_dir, strerror(errno));
      return false;
    }
    char previous[sizeof(temp_dir)];
    strcpy(previous, temp_dir);
    char *parent = dirname(temp_dir);
    if (!parent || strcmp(parent, previous) == 0 || strcmp(parent, ".") == 0 ||
        strcmp(parent, "/") == 0) {
      LOG_WARN("is_safe_dest_path: rejected — no valid existing parent "
               "directory for '%s'",
               dir);
      return false;
    }
    char parent_copy[1024];
    strncpy(parent_copy, parent, sizeof(parent_copy) - 1);
    parent_copy[sizeof(parent_copy) - 1] = '\0';
    strncpy(temp_dir, parent_copy, sizeof(temp_dir) - 1);
    temp_dir[sizeof(temp_dir) - 1] = '\0';
  }

  const char *configured_root = get_allowed_root();
  char resolved_root[PATH_MAX];
  if (realpath(configured_root, resolved_root) == NULL) {
    LOG_WARN("is_safe_dest_path: rejected — allowed root '%s' is invalid",
             configured_root);
    return false;
  }

  size_t root_len = strlen(resolved_root);
  if (strncmp(resolved_dir, resolved_root, root_len) != 0) {
    LOG_WARN("is_safe_dest_path: rejected — '%s' outside allowed root '%s'",
             resolved_dir, resolved_root);
    return false;
  }
  if (resolved_dir[root_len] != '\0' && resolved_dir[root_len] != '/')
    return false;

  char base_buf[1024];
  strncpy(base_buf, path, sizeof(base_buf) - 1);
  base_buf[sizeof(base_buf) - 1] = '\0';
  char *base = basename(base_buf);
  if (strchr(base, '/') != NULL || strcmp(base, "..") == 0 ||
      strcmp(base, ".") == 0)
    return false;

  return true;
}

#endif
bool category_destination(const char *base_path, const char *name,
                          const Category *category, char *out, size_t capacity) {
  if (!category->default_dir[0])
    return false;
  char directory[IPC_MAX_PATH_LEN];
  const char *leaf = path_last_component(base_path);
  size_t length = (size_t)(leaf - base_path);
  if (!length || length >= sizeof(directory))
    return false;
  memcpy(directory, base_path, length);
  directory[length] = 0;
  char folder[IPC_MAX_PATH_LEN];
  if (strpbrk(category->default_dir, "/\\:")) {
    /* Existing custom categories can carry an absolute directory. */
    if (!path_join(category->default_dir, name, out, capacity) ||
        !is_safe_dest_path(out))
      return false;
    return true;
  }
  if (!is_safe_dest_path(base_path) ||
      !path_join(directory, category->default_dir, folder, sizeof(folder)) ||
      !path_join(folder, name, out, capacity))
    return false;
#ifdef _WIN32
  if (!file_download_create_subfolder(base_path, category->default_dir))
    return false;
#else
  if (!is_safe_dest_path(out) || cdm_path_create(folder) != 0)
    return false;
#endif
  return is_safe_dest_path(out);
}

/**
 * One‑time initialisation of the global mutex.
 */
static void initialize_mutex(void) { dm_mutex_init(&g_mutex); }

static void ensure_mutex(void) { call_once(&g_mutex_once, initialize_mutex); }

/* Lifecycle */

static void remember_source_page(Download *download, const RequestOptions *options) {
  if (!options || !options->referrer[0]) return;
  char page[sizeof(download->source_page)];
  if (!url_normalize(options->referrer, page, sizeof(page))) return;
  char *authority = strstr(page, "://") + 3;
  if (memchr(authority, '@', strcspn(authority, "/?#"))) return;
  if (options->browser_context) page[strcspn(page, "?#")] = 0;
  strcpy(download->source_page, page);
}

static uint32_t add_download(const char *url, const char *dest_path,
                             const RequestOptions *opts, bool auto_filename) {
  ensure_mutex();

  if (!is_safe_dest_path(dest_path))
    return 0;

  Download *d = calloc(1, sizeof(Download));
  if (!d)
    return 0;

  strncpy(d->url, url, sizeof(d->url) - 1);
  d->url[sizeof(d->url) - 1] = '\0';
  strncpy(d->dest_path, dest_path, sizeof(d->dest_path) - 1);
  d->dest_path[sizeof(d->dest_path) - 1] = '\0';
  atomic_store(&d->auto_filename, auto_filename);
  d->media_kind = opts ? opts->media_kind : DOWNLOAD_MEDIA_NONE;
  if (opts && opts->strict_stream) {
    d->strict_stream = true;
    memcpy(d->stream_layout, opts->stream_layout, sizeof(d->stream_layout));
  }
  d->site_grab = opts && opts->site_grab;
  d->site_grab_public = opts && opts->site_grab_public;
  if (opts) {
    memcpy(d->site_format_id, opts->site_format_id, sizeof(d->site_format_id));
    d->site_format_has_audio = opts->site_format_has_audio;
    d->browser_expected_size = opts->browser_expected_size;
  }
  d->requires_browser_context = opts && opts->browser_context;
  remember_source_page(d, opts);

  if (request_options_present(opts) || d->requires_browser_context) {
    d->request = malloc(sizeof(*d->request));
    if (!d->request) {
      free(d);
      return 0;
    }
    *d->request = *opts;
    d->request->initial_mirrors = NULL;
    d->request->initial_mirror_count = 0;
  }

  d->status = DOWNLOAD_QUEUED;
  atomic_init(&d->speed_limit, opts ? opts->speed_limit_bps : 0);
  atomic_init(&d->bandwidth.next_us, 0);
  atomic_init(&d->bandwidth.received, 0);
  d->priority = 0;
  d->queue_id = opts && opts->queue_id ? opts->queue_id : 1;
  d->created_at = time(NULL);
  d->transfer_metrics.eta_seconds = UINT64_MAX;

  dm_mutex_lock(&g_mutex);
  d->id = g_next_id++;
  d->next = g_head;
  g_head = d;
  dm_mutex_unlock(&g_mutex);

  return d->id;
}

uint32_t queue_manager_add(const char *url, const char *dest_path,
                           const RequestOptions *opts) {
  return add_download(url, dest_path, opts, false);
}

uint32_t queue_manager_add_auto(const char *url, const char *dest_path,
                                const RequestOptions *opts) {
  return add_download(url, dest_path, opts, true);
}

void queue_manager_add_existing(Download *d) {
  ensure_mutex();

  dm_mutex_lock(&g_mutex);
  d->transfer_metrics = (DownloadTransferMetrics){.eta_seconds = UINT64_MAX};
  if (d->id >= g_next_id)
    g_next_id = d->id + 1;
  d->next = g_head;
  g_head = d;
  dm_mutex_unlock(&g_mutex);
}

void queue_manager_seed_next_id(uint32_t min_next_id) {
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  if (min_next_id > g_next_id)
    g_next_id = min_next_id;
  dm_mutex_unlock(&g_mutex);
}

static int remove_http_output(Download *download) {
  FileIdentity identity;
  if (download->has_file_identity) {
    identity = download->file_identity;
  } else {
#ifndef _WIN32
    if (db_get_posix_output(download->id, &identity) != 1)
      return -1;
#else
    return -1;
#endif
  }
  char partial[sizeof(download->dest_path)];
  if (!file_download_partial_path(download->dest_path, download->id,
                                  partial, sizeof(partial)))
    return -1;
  const char *path = partial;
  int status = file_download_owned_status(path, &identity, NULL);
  if (status == 0) {
    path = download->dest_path;
    status = file_download_owned_status(path, &identity, NULL);
  }
  if (status < 0 || (status == 1 && file_download_remove_owned(path, &identity) != 0) ||
      (download->id && db_set_http_output(download->id, HTTP_OUTPUT_DIRECT) != 0))
    return -1;
  download->http_output = HTTP_OUTPUT_DIRECT;
  download->reserved_file = false;
  download->has_file_identity = false;
  return 0;
}

int queue_manager_remove_owned_output(Download *download) {
  if (download->http_output != HTTP_OUTPUT_DIRECT)
    return remove_http_output(download);
#ifdef _WIN32
  if (!download->has_file_identity)
    return 0;
  if (download->media_kind == DOWNLOAD_MEDIA_HLS ||
      download->media_kind == DOWNLOAD_MEDIA_DASH ||
      (download->media_kind == DOWNLOAD_MEDIA_VIDEO && download->site_format_id[0])) {
    DbMediaPublication publication;
    int pending = db_load_media_publication(download->id, &publication);
    if (pending < 0)
      return -1;
    if (pending == 0) {
      media_discard_job_assets(download->id, download->dest_path,
                               &download->file_identity);
    } else {
      if (!download->media_pending_scan) {
        DbOwnedMedia output;
        int recovered = media_recover_publication(download->id, &output);
        if (recovered < 0)
          return -1;
        if (recovered == 1) {
          strcpy(download->dest_path, output.path);
          download->file_identity = output.primary_identity;
          download->media_pending_scan = true;
        }
      }
      media_discard_job_assets(download->id, publication.reservation,
                               &publication.reservation_identity);
    }
  }
  if (download->media_pending_scan) {
    DbOwnedMedia output;
    if (db_get_owned_media(download->id, &output) != 0 ||
        (output.companion[0] && (!output.has_companion_identity ||
         (file_download_remove_owned(output.companion, &output.companion_identity) != 0 &&
          GetLastError() != ERROR_FILE_NOT_FOUND))))
      return -1;
  }
  if (file_download_remove_owned(download->dest_path,
                                 &download->file_identity) != 0 &&
      GetLastError() != ERROR_FILE_NOT_FOUND)
    return -1;
  download->has_file_identity = false;
  download->reserved_file = false;
  if (download->media_pending_scan && db_delete_media_publication(download->id) != 0)
    return -1;
  download->media_pending_scan = false;
  return 0;
#else
  if (download->media_kind == DOWNLOAD_MEDIA_NONE && !download->reserved_file &&
      !download->chunk_count)
    return 0;
  return !download->dest_path[0] || unlink(download->dest_path) == 0 ||
                 errno == ENOENT ? 0 : -1;
#endif
}

void queue_manager_remove(uint32_t id) {
  ensure_mutex();

  dm_mutex_lock(&g_mutex);
  Download **prev_ptr = &g_head;
  while (*prev_ptr != NULL) {
    Download *cur = *prev_ptr;
    if (cur->id == id) {
      if (cur->status == DOWNLOAD_ACTIVE || cur->worker_owned) {
        if (cur->status == DOWNLOAD_ACTIVE)
          atomic_store(&cur->cancel_requested, true);
        dm_mutex_unlock(&g_mutex);
        return;
      }
      *prev_ptr = cur->next;
      (void)queue_manager_remove_owned_output(cur);
      free_download(cur);
      break;
    }
    prev_ptr = &cur->next;
  }
  dm_mutex_unlock(&g_mutex);
}

bool queue_manager_forget_locked(uint32_t id) {
  Download **prev_ptr = &g_head;
  while (*prev_ptr != NULL) {
    Download *current = *prev_ptr;
    if (current->id == id) {
      if (current->status == DOWNLOAD_ACTIVE || current->worker_owned)
        return false;
      *prev_ptr = current->next;
      free_download(current);
      return true;
    }
    prev_ptr = &current->next;
  }
  return false;
}

bool queue_manager_can_forget_locked(uint32_t id) {
  for (Download *current = g_head; current; current = current->next) {
    if (current->id == id)
      return current->status != DOWNLOAD_ACTIVE && !current->worker_owned;
  }
  return true;
}

bool queue_manager_has_workers_locked(void) {
  for (Download *current = g_head; current; current = current->next)
    if (current->status == DOWNLOAD_ACTIVE || current->worker_owned)
      return true;
  return false;
}

/* Query */

Download *queue_manager_find_by_id(uint32_t id) {
  ensure_mutex();
  Download *found = NULL;

  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id) {
      found = cur;
      break;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return found;
}

Download *queue_manager_find_next_queued(void) {
  /* Caller must hold g_mutex. */
  Download *best = NULL;
  time_t now = time(NULL);
  Queue *queues = NULL;
  size_t queue_count = 0;
  if (queue_list(&queues, &queue_count) != 0)
    return NULL;
  int best_queue_priority = 0;
  for (size_t i = 0; i < queue_count; ++i) {
    const Queue *queue = &queues[i];
    /* queue_list is ordered by descending priority. Equal-priority queues
     * still compete by job age, priority and ID. Check rolling usage once
     * per queue, even if thousands of its jobs are waiting. */
    if (best && queue->priority < best_queue_priority)
      break;
    if (scheduler_queue_state(queue, now) == SCHEDULED_IDLE ||
        !db_queue_quota_available(queue, now))
      continue;
    int active = 0;
    Download *candidate = best;
    for (Download *cur = g_head; cur; cur = cur->next) {
      if ((cur->queue_id ? cur->queue_id : 1) != queue->id)
        continue;
      if (cur->status == DOWNLOAD_ACTIVE)
        ++active;
      if (cur->status != DOWNLOAD_QUEUED || cur->worker_owned ||
          cur->next_retry_at > now)
        continue;
      if (!candidate || cur->created_at < candidate->created_at ||
          (cur->created_at == candidate->created_at &&
           (cur->priority > candidate->priority ||
            (cur->priority == candidate->priority && cur->id < candidate->id))))
        candidate = cur;
    }
    if (candidate &&
        (!queue->max_concurrent || active < queue->max_concurrent)) {
      best = candidate;
      best_queue_priority = queue->priority;
    }
  }
  free(queues);
  return best;
}

int queue_manager_apply_schedule(uint32_t queue_id, bool active,
                                 uint32_t *resumed_ids, int capacity) {
  if (!queue_id || capacity < 0 || (capacity && !resumed_ids))
    return -1;
  ensure_mutex();
  int resumed = 0;
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur; cur = cur->next) {
    if ((cur->queue_id ? cur->queue_id : 1) != queue_id)
      continue;
    if (!active && cur->status == DOWNLOAD_ACTIVE && !cur->schedule_paused &&
        !atomic_load(&cur->finishing) && !atomic_load(&cur->cancel_requested) &&
        !atomic_load(&cur->pause_requested)) {
      if (db_set_schedule_paused(cur->id, true) == 0) {
        cur->schedule_paused = true;
        atomic_store(&cur->pause_requested, true);
      } else
        LOG_WARN("Could not persist scheduled pause for download %u", cur->id);
    } else if (active && cur->schedule_paused) {
      if (cur->status == DOWNLOAD_PAUSED) {
        if (needs_browser_context(cur))
          continue;
        if (resumed >= capacity)
          continue;
        if (db_resume_scheduled_download(cur->id) != 0) {
          LOG_WARN("Could not resume scheduled download %u", cur->id);
          continue;
        }
        cur->schedule_paused = false;
        atomic_store(&cur->pause_requested, false);
        cur->retry_count = 0;
        cur->next_retry_at = 0;
        cur->last_error[0] = 0;
        db_update_site_error(cur->id, "");
        cur->status = DOWNLOAD_QUEUED;
        resumed_ids[resumed++] = cur->id;
      } else if (cur->status != DOWNLOAD_ACTIVE &&
                 db_set_schedule_paused(cur->id, false) == 0) {
        cur->schedule_paused = false;
      }
    }
  }
  dm_mutex_unlock(&g_mutex);
  return resumed;
}

int queue_manager_count_by_status(DownloadStatus s) {
  ensure_mutex();
  int count = 0;

  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->status == s)
      count++;
  }
  dm_mutex_unlock(&g_mutex);
  return count;
}

int queue_manager_count_by_status_locked(DownloadStatus s) {
  int count = 0;
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->status == s)
      count++;
  }
  return count;
}

bool queue_manager_get_status(uint32_t id, DownloadStatus *out_status) {
  if (!out_status)
    return false;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id) {
      *out_status = cur->status;
      dm_mutex_unlock(&g_mutex);
      return true;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return false;
}

bool queue_manager_get_media_kind(uint32_t id, DownloadMediaKind *out) {
  if (!out)
    return false;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  for (Download *d = g_head; d; d = d->next) {
    if (d->id == id) {
      *out = d->media_kind;
      dm_mutex_unlock(&g_mutex);
      return true;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return false;
}
bool queue_manager_get_site_grab(uint32_t id, bool *out) {
  if (!out)
    return false;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  bool found = false;
  for (Download *d = g_head; d; d = d->next)
    if (d->id == id) {
      *out = d->site_grab;
      found = true;
      break;
    }
  dm_mutex_unlock(&g_mutex);
  return found;
}
bool queue_manager_get_site_public(uint32_t id, bool *out) {
  if (!out) return false;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  bool found = false;
  for (Download *d = g_head; d; d = d->next)
    if (d->id == id) {
      *out = d->site_grab_public;
      found = true;
      break;
    }
  dm_mutex_unlock(&g_mutex);
  return found;
}
bool queue_manager_get_site_format(uint32_t id, char out[64], bool *has_audio) {
  if (!out || !has_audio) return false;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  bool found = false;
  for (Download *d = g_head; d; d = d->next)
    if (d->id == id) {
      memcpy(out, d->site_format_id, sizeof(d->site_format_id));
      *has_audio = d->site_format_has_audio;
      found = true;
      break;
    }
  dm_mutex_unlock(&g_mutex);
  return found;
}
bool queue_manager_get_error(uint32_t id, char *out, size_t capacity) {
  if (!out || !capacity)
    return false;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  bool found = false;
  for (Download *d = g_head; d; d = d->next)
    if (d->id == id) {
      size_t length = strlen(d->last_error);
      if (length >= capacity)
        length = capacity - 1;
      memcpy(out, d->last_error, length);
      out[length] = 0;
      found = true;
      break;
    }
  dm_mutex_unlock(&g_mutex);
  return found;
}
void queue_manager_set_site_error(uint32_t id, const char *error) {
  if (!error || strlen(error) >= 256)
    return;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  for (Download *d = g_head; d; d = d->next)
    if (d->id == id) {
      if (db_update_site_error(id, error) == 0)
        strcpy(d->last_error, error);
      break;
    }
  dm_mutex_unlock(&g_mutex);
}

bool queue_manager_get_runtime_snapshot(uint32_t id,
                                        DownloadRuntimeSnapshot *out) {
  if (!out)
    return false;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id) {
      out->address_expired = cur->status == DOWNLOAD_ERROR && strstr(cur->last_error, DOWNLOAD_ADDRESS_EXPIRED_ERROR) != NULL;
      out->media_kind = cur->media_kind;
      out->finishing = atomic_load(&cur->finishing);
      out->status = cur->status;
      out->total_size = cur->total_size;
      out->estimated_total_size = cur->estimated_total_size
          ? cur->estimated_total_size : cur->browser_expected_size;
      out->bytes_downloaded = atomic_load(&cur->bytes_downloaded);
      out->transfer_metrics = cur->transfer_metrics;
      memcpy(out->dest_path, cur->dest_path, sizeof(out->dest_path));
      out->chunk_count = cur->chunk_count;
      if (out->chunk_count > QM_MAX_CHUNKS)
        out->chunk_count = QM_MAX_CHUNKS;
      memcpy(out->chunks, cur->chunks,
             (size_t)out->chunk_count * sizeof(out->chunks[0]));
      dm_mutex_unlock(&g_mutex);
      return true;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return false;
}

int queue_manager_snapshot_active_progress(DownloadProgressSnapshot *out,
                                           int max) {
  ensure_mutex();
  int n = 0;
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL && n < max; cur = cur->next) {
    if (cur->status == DOWNLOAD_ACTIVE) {
      out[n].id = cur->id;
      out[n].bytes_downloaded = atomic_load(&cur->bytes_downloaded);
      out[n].total_size = cur->total_size;
      out[n].estimated_total_size = cur->estimated_total_size
          ? cur->estimated_total_size : cur->browser_expected_size;
      out[n].transfer_metrics = cur->transfer_metrics;
      n++;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return n;
}

void queue_manager_set_transfer_metrics(uint32_t id,
                                        DownloadTransferMetrics metrics) {
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id && cur->status == DOWNLOAD_ACTIVE) {
      cur->transfer_metrics = metrics;
      break;
    }
  }
  dm_mutex_unlock(&g_mutex);
}

int queue_manager_snapshot_chunk_progress(ChunkProgressSnapshot *out, int max) {
  ensure_mutex();
  int n = 0;
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL && n < max; cur = cur->next) {
    if (cur->status != DOWNLOAD_ACTIVE)
      continue;
    for (int j = 0; j < cur->chunk_count && n < max; j++) {
      out[n].download_id = cur->id;
      out[n].range_start = cur->chunks[j].range_start;
      out[n].bytes_done = atomic_load(&cur->chunk_live_bytes[j]);
      n++;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return n;
}

/* Status / control */

void queue_manager_update_status(uint32_t id, DownloadStatus new_status) {
  ensure_mutex();

  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id) {
      if (new_status == DOWNLOAD_ACTIVE && cur->status != DOWNLOAD_ACTIVE) {
        cur->transfer_metrics =
            (DownloadTransferMetrics){.eta_seconds = UINT64_MAX};
        cur->estimated_total_size = 0;
      }
      cur->status = new_status;
      if (new_status == DOWNLOAD_DONE || new_status == DOWNLOAD_ERROR ||
          new_status == DOWNLOAD_CANCELED)
        clear_browser_request(cur);
      break;
    }
  }
  dm_mutex_unlock(&g_mutex);
}

bool queue_manager_cancel(uint32_t id) {
  ensure_mutex();
  bool was_active = false;

  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id) {
      if (cur->status == DOWNLOAD_DONE)
        break;
      if (cur->status == DOWNLOAD_ACTIVE) {
        atomic_store(&cur->cancel_requested, true);
        was_active = true;
      } else {
        cur->status = DOWNLOAD_CANCELED;
        if (!cur->worker_owned)
          queue_manager_discard_media_checkpoint(cur);
        clear_browser_request(cur);
      }
      break;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return was_active;
}

void queue_manager_clear_resume_state(uint32_t id) {
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id != id)
      continue;
#ifndef CDM_WINDOWS_LIFECYCLE
    if (cur->media_kind == DOWNLOAD_MEDIA_HLS) hls_discard_state(cur->dest_path);
    if (cur->media_kind == DOWNLOAD_MEDIA_DASH) dash_discard_state(cur->dest_path);
#endif
    queue_manager_discard_media_checkpoint(cur);
    memset(cur->chunks, 0, sizeof(cur->chunks));
    cur->chunk_count = 0;
    cur->total_size = 0;
    cur->progress = 0.0f;
    cur->retry_count = 0;
    cur->next_retry_at = 0;
    atomic_store(&cur->bytes_downloaded, 0);
    for (int i = 0; i < QM_MAX_CHUNKS; i++)
      atomic_store(&cur->chunk_live_bytes[i], 0);
    break;
  }
  dm_mutex_unlock(&g_mutex);
}

bool queue_manager_set_speed_limit(uint32_t id, uint64_t cap) {
  ensure_mutex();
  bool updated = false;
  dm_mutex_lock(&g_mutex);
  for (Download *d = g_head; d; d = d->next) {
    if (d->id == id && cap <= INT64_MAX && db_set_speed_limit(id, cap) == 0) {
      atomic_store(&d->speed_limit, cap);
      updated = true;
      break;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return updated;
}

bool queue_manager_pause(uint32_t id) {
  ensure_mutex();
  bool was_active = false;

  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id) {
      if (cur->status == DOWNLOAD_ACTIVE) {
        atomic_store(&cur->pause_requested, true);
        was_active = true;
      } else if (cur->status == DOWNLOAD_QUEUED) {
        cur->status = DOWNLOAD_PAUSED;
      }
      break;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return was_active;
}

bool queue_manager_resume(uint32_t id) {
  ensure_mutex();
  bool resumed = false;

  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur != NULL; cur = cur->next) {
    if (cur->id == id) {
      if (needs_browser_context(cur))
        break;
      if (cur->status == DOWNLOAD_PAUSED || cur->status == DOWNLOAD_ERROR) {
        if (cur->schedule_paused) {
          int persisted = cur->status == DOWNLOAD_PAUSED
                              ? db_resume_scheduled_download(cur->id)
                              : db_set_schedule_paused(cur->id, false);
          if (persisted != 0)
            break;
        }
        cur->schedule_paused = false;
        atomic_store(&cur->pause_requested, false);
        atomic_store(&cur->cancel_requested, false);
        cur->retry_count = 0;
        cur->next_retry_at = 0;
        cur->status = DOWNLOAD_QUEUED;
        resumed = true;
      }
      break;
    }
  }
  dm_mutex_unlock(&g_mutex);
  return resumed;
}

int queue_manager_refresh_browser_context(uint32_t id,
                                           const RequestOptions *options) {
  if (!options || !options->browser_context)
    return false;
  ensure_mutex();
  int refreshed = 0;
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur; cur = cur->next) {
    if (cur->id != id) continue;
    if (cur->requires_browser_context && !cur->request &&
        (cur->status == DOWNLOAD_PAUSED || cur->status == DOWNLOAD_ERROR)) {
      RequestOptions *copy = malloc(sizeof(*copy));
      if (!copy) { refreshed = -1; break; }
      int saved = cur->schedule_paused && cur->status == DOWNLOAD_PAUSED
                      ? db_resume_scheduled_download(cur->id)
                      : db_update_status(cur->id, "QUEUED");
      if (saved != 0) { free(copy); refreshed = -1; break; }
      *copy = *options;
      cur->request = copy;
      cur->browser_expected_size = options->browser_expected_size;
      cur->schedule_paused = false;
      atomic_store(&cur->pause_requested, false);
      atomic_store(&cur->cancel_requested, false);
      cur->retry_count = 0;
      cur->next_retry_at = 0;
      cur->status = DOWNLOAD_QUEUED;
      refreshed = 1;
    }
    break;
  }
  dm_mutex_unlock(&g_mutex);
  return refreshed;
}

void queue_manager_clear_browser_contexts(void) {
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  for (Download *cur = g_head; cur; cur = cur->next)
    clear_browser_request(cur);
  dm_mutex_unlock(&g_mutex);
}

/* Internal (use with care) */

void queue_manager_reassign_queue_locked(uint32_t old_id) {
  if (old_id <= 1)
    return;
  for (Download *cur = g_head; cur; cur = cur->next)
    if (cur->queue_id == old_id)
      cur->queue_id = 1;
}

void *queue_manager_get_mutex(void) {
  ensure_mutex();
  return &g_mutex;
}

int queue_manager_refresh_url(uint32_t id) {
  ensure_mutex();
  char url[2048], etag[256], modified[128];
  RequestOptions options = {0};
  DownloadStatus status;
  uint64_t size, bytes;
  int chunks;
  volatile unsigned char *secret = (volatile unsigned char *)&options;
  dm_mutex_lock(&g_mutex);
  Download *d = g_head;
  while (d && d->id != id) d = d->next;
  if (!d) { dm_mutex_unlock(&g_mutex); return IPC_RESULT_NOT_FOUND; }
  if (d->strict_stream || d->status == DOWNLOAD_ACTIVE ||
      (d->requires_browser_context && !d->request)) {
    dm_mutex_unlock(&g_mutex);
    return IPC_RESULT_REJECTED;
  }
  memcpy(url, d->url, sizeof(url));
  memcpy(etag, d->etag, sizeof(etag));
  memcpy(modified, d->last_modified, sizeof(modified));
  if (d->request) options = *d->request;
  status = d->status;
  size = d->total_size;
  bytes = atomic_load(&d->bytes_downloaded);
  chunks = d->chunk_count;
  if (!d->head_cache)
    d->head_cache = curl_head_cache_create();
  CurlHeadCache *cache = d->head_cache;
  curl_head_cache_retain(cache);
  dm_mutex_unlock(&g_mutex);

  RequestContext context = {
      .cookie = options.cookie, .referrer = options.referrer,
      .extra_headers = options.extra_headers, .auth_user = options.auth_user,
      .negotiated_auth = options.negotiated_auth,
      .auth_password = options.auth_password,
      .user_agent = options.user_agent[0] ? options.user_agent : NULL,
      .sensitive = options.browser_context, .head_cache = cache};
  FileInfo info = {0};
  int result = IPC_RESULT_ERROR;
  if (curl_client_head(url, &context, &info) != 0 ||
      (strncmp(info.effective_url, "http://", 7) != 0 &&
       strncmp(info.effective_url, "https://", 8) != 0))
    goto clear;

  /* Future requests with credentials must still start at their original URL. */
  const char *refresh_url = options.auth_user[0] || options.auth_password[0] ||
                            options.negotiated_auth ? url : info.effective_url;
  dm_mutex_lock(&g_mutex);
  d = g_head;
  while (d && d->id != id) d = d->next;
  if (!d) result = IPC_RESULT_NOT_FOUND;
  else if (d->status != status || d->status == DOWNLOAD_ACTIVE ||
           d->total_size != size || d->chunk_count != chunks ||
           atomic_load(&d->bytes_downloaded) != bytes ||
           strcmp(d->url, url) || strcmp(d->etag, etag) ||
           strcmp(d->last_modified, modified) ||
           (d->request && memcmp(d->request, &options, sizeof(options))) ||
           (!d->request && options.browser_context))
    result = IPC_RESULT_REJECTED;
  /* Never replace the validators that protect existing resume chunks. A
   * changed resource must be re-downloaded, not spliced into partial bytes. */
  else if (chunks > 0 && (size != info.total_size ||
           strcmp(etag, info.etag) || strcmp(modified, info.last_modified)))
    result = IPC_RESULT_REJECTED;
  else if (db_refresh_download(id, refresh_url, info.total_size,
                               info.etag, info.last_modified) == 0) {
    memcpy(d->url, refresh_url, sizeof(d->url));
    memcpy(d->etag, info.etag, sizeof(d->etag));
    memcpy(d->last_modified, info.last_modified, sizeof(d->last_modified));
    d->total_size = info.total_size;
    result = IPC_RESULT_OK;
  }
  dm_mutex_unlock(&g_mutex);
clear:
  curl_head_cache_release(cache);
  /* The snapshot may contain browser cookies or authentication credentials. */
  for (size_t i = 0; i < sizeof(options); i++) secret[i] = 0;
  return result;
}

static bool address_refreshable(const Download *d) {
  return d && !d->worker_owned && !d->strict_stream && !d->site_grab && !d->site_format_id[0] &&
      (d->media_kind == DOWNLOAD_MEDIA_NONE || d->media_kind == DOWNLOAD_MEDIA_VIDEO) &&
      d->http_output != HTTP_OUTPUT_READY &&
      (d->status == DOWNLOAD_PAUSED || d->status == DOWNLOAD_ERROR);
}

static bool session_refreshable(const Download *d) {
  if (!d || d->site_grab || d->pending_media_request ||
      atomic_load(&d->finishing) || atomic_load(&d->cancel_requested))
    return false;
  bool media = d->media_kind == DOWNLOAD_MEDIA_HLS ||
               d->media_kind == DOWNLOAD_MEDIA_DASH ||
               (d->media_kind == DOWNLOAD_MEDIA_VIDEO && d->site_format_id[0]);
  return media && (d->status == DOWNLOAD_PAUSED || d->status == DOWNLOAD_ERROR ||
                   d->status == DOWNLOAD_ACTIVE);
}

static bool install_media_request(Download *d, RequestOptions *request) {
  if (db_resume_media_session(d->id) != 0)
    return false;
  discard_session(d->request);
  d->request = request;
  d->requires_browser_context = true;
  d->browser_expected_size = request->browser_expected_size;
  d->last_error[0] = 0;
  d->schedule_paused = false;
  d->retry_count = 0;
  d->next_retry_at = 0;
  atomic_store(&d->pause_requested, false);
  d->status = DOWNLOAD_QUEUED;
  return true;
}

void queue_manager_finish_media_refresh_locked(Download *d) {
  RequestOptions *pending = d->pending_media_request;
  d->pending_media_request = NULL;
  if (pending && (d->status == DOWNLOAD_DONE || d->status == DOWNLOAD_CANCELED ||
                  atomic_load(&d->cancel_requested) || !install_media_request(d, pending)))
    discard_session(pending);
}

static int replace_media_session_locked(Download *d, const char *url,
                                        const RequestOptions *session) {
  if (session->media_kind != DOWNLOAD_MEDIA_NONE && session->media_kind != d->media_kind)
    return IPC_RESULT_REJECTED;
  if (d->media_kind == DOWNLOAD_MEDIA_VIDEO) {
    if (!session->youtube_request_b64[0] || !session->youtube_sabr_url[0] ||
        strcmp(d->url, url) || strcmp(d->site_format_id, session->site_format_id))
      return IPC_RESULT_REJECTED;
  }
  RequestOptions *copy = malloc(sizeof(*copy));
  if (!copy) return IPC_RESULT_ERROR;
  *copy = d->request ? *d->request : (RequestOptions){0};
  if (!d->request) {
    IpcDownloadDetails details = {0};
    if (db_get_download_details(d->id, &details) == 0)
      memcpy(copy->expected_sha256, details.expected_sha256, sizeof(copy->expected_sha256));
    volatile unsigned char *bytes = (volatile unsigned char *)&details;
    for (size_t i = 0; i < sizeof(details); ++i)
      bytes[i] = 0;
  }
  memcpy(copy->auth_user, session->auth_user, sizeof(copy->auth_user));
  memcpy(copy->auth_password, session->auth_password, sizeof(copy->auth_password));
  copy->negotiated_auth = session->negotiated_auth;
  memcpy(copy->cookie, session->cookie, sizeof(copy->cookie));
  memcpy(copy->referrer, session->referrer, sizeof(copy->referrer));
  memcpy(copy->extra_headers, session->extra_headers, sizeof(copy->extra_headers));
  memcpy(copy->user_agent, session->user_agent, sizeof(copy->user_agent));
  memcpy(copy->youtube_sabr_url, session->youtube_sabr_url, sizeof(copy->youtube_sabr_url));
  memcpy(copy->youtube_request_b64, session->youtube_request_b64, sizeof(copy->youtube_request_b64));
  if (session->hls_audio_url[0])
    memcpy(copy->hls_audio_url, session->hls_audio_url, sizeof(copy->hls_audio_url));
  if (session->youtube_height)
    copy->youtube_height = session->youtube_height;
  if (session->browser_expected_size)
    copy->browser_expected_size = session->browser_expected_size;
  copy->browser_context = true;
  copy->public_audio_context = false;
  copy->media_kind = d->media_kind;
  strcpy(copy->media_refresh_url, url);
  if (d->worker_owned) {
    d->pending_media_request = copy;
    atomic_store(&d->pause_requested, true);
  } else if (!install_media_request(d, copy)) {
    discard_session(copy);
    return IPC_RESULT_ERROR;
  }
  return IPC_RESULT_OK;
}

bool queue_manager_refresh_source(uint32_t id, char source[2049]) {
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  Download *d = g_head;
  while (d && d->id != id) d = d->next;
  bool ok = address_refreshable(d) || session_refreshable(d);
  if (ok) {
    if (d->source_page[0])
      snprintf(source, 2049, "%s", d->source_page);
    else {
      snprintf(source, 2049, "%s", d->url);
      char *authority = strstr(source, "://");
      if (!authority) ok = false;
      else {
        authority += 3;
        authority[strcspn(authority, "/?#")] = 0;
        ok = !strchr(authority, '@');
        strcat(source, "/");
      }
    }
  }
  dm_mutex_unlock(&g_mutex);
  char normalized[2049];
  return ok && url_normalize(source, normalized, sizeof(normalized));
}

int queue_manager_replace_address(uint32_t id, const char *url,
                                  const RequestOptions *session, bool force) {
  char normalized[2048];
  if (strlen(url) >= sizeof(normalized) || !url_normalize(url, normalized, sizeof(normalized)))
    return IPC_RESULT_REJECTED;
  ensure_mutex();
  dm_mutex_lock(&g_mutex);
  Download *d = g_head;
  while (d && d->id != id) d = d->next;
  if (session_refreshable(d)) {
    int result = replace_media_session_locked(d, normalized, session);
    dm_mutex_unlock(&g_mutex);
    return result;
  }
  bool eligible = address_refreshable(d) && !session->media_kind;
  dm_mutex_unlock(&g_mutex);
  if (!eligible)
    return IPC_RESULT_REJECTED;

  RequestContext ctx = {.cookie = session->cookie, .referrer = session->referrer,
      .extra_headers = session->extra_headers, .probe_range = true,
      .sensitive = session->browser_context || session->extra_headers[0] || session->cookie[0] || session->referrer[0],
      .user_agent = session->user_agent[0] ? session->user_agent : NULL};
  FileInfo info;
  if (curl_client_head(url, &ctx, &info) != 0 || info.html_response ||
      !url_normalize(info.effective_url, normalized, sizeof(normalized)))
    return IPC_RESULT_ERROR;
  int result = IPC_RESULT_REJECTED;
  dm_mutex_lock(&g_mutex);
  d = g_head;
  while (d && d->id != id) d = d->next;
  if (address_refreshable(d)) {
    bool partial = d->chunk_count || atomic_load(&d->bytes_downloaded);
    bool same_date = !d->etag[0] && info.strong_last_modified && db_http_has_strong_date(id) &&
        !strcmp(d->last_modified, info.last_modified);
    bool same = d->total_size == info.total_size && info.total_size &&
        info.supports_ranges && (same_date ||
        (http_download_validator(d->etag, "", false)[0] && !strcmp(d->etag, info.etag)));
    bool mismatch = (partial && !same) ||
        (d->total_size && d->total_size != info.total_size) ||
        (d->etag[0] && strcmp(d->etag, info.etag));
    if (mismatch && !force) {
      result = IPC_REFRESH_MISMATCH;
    } else {
      RequestOptions *replacement = malloc(sizeof(*replacement));
      result = IPC_RESULT_ERROR;
      if (replacement) {
        *replacement = *session;
        IpcDownloadDetails saved = {0};
        if (db_get_download_details(id, &saved) != 0) {
          free(replacement);
          dm_mutex_unlock(&g_mutex);
          return IPC_RESULT_ERROR;
        }
        strcpy(replacement->expected_sha256, saved.expected_sha256);
        replacement->speed_limit_bps = saved.speed_limit_bps;
        if (db_replace_address(id, info.effective_url, info.total_size, info.etag,
                               info.last_modified, replacement, mismatch) == 0) {
          clear_browser_request(d);
          free(d->request);
          d->request = replacement;
          remember_source_page(d, replacement);
          d->verified_address = true;
          d->requires_browser_context = replacement->browser_context;
          d->browser_expected_size = 0;
          strcpy(d->url, info.effective_url);
          strcpy(d->etag, info.etag);
          strcpy(d->last_modified, info.last_modified);
          d->total_size = info.total_size;
          if (mismatch) {
            d->progress = 0;
            d->chunk_count = 0;
            atomic_store(&d->bytes_downloaded, 0);
          }
          d->last_error[0] = 0;
          d->schedule_paused = false;
          atomic_store(&d->pause_requested, false);
          atomic_store(&d->cancel_requested, false);
          d->retry_count = 0;
          d->next_retry_at = 0;
          d->status = DOWNLOAD_QUEUED;
          result = IPC_RESULT_OK;
        } else {
          free(replacement);
        }
      }
    }
  }
  dm_mutex_unlock(&g_mutex);
  return result;
}
