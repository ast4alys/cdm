// SPDX-License-Identifier: MIT
#include "media_assets.h"
#include "media_publication.h"
#include "media_remux.h"
#include "../platform/thread.h"
#include "../platform/paths.h"
#include "../utils/config.h"

#include <stdlib.h>
#include <string.h>

static const char owner_suffix[] = ".owner";

static bool stopped(const Download *d) {
  return atomic_load(&d->cancel_requested) || atomic_load(&d->pause_requested);
}

static bool missing(void) {
  DWORD error = GetLastError();
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

static bool owner_path(const char *name, char path[MEDIA_STAGE_NAME_MAX]) {
  int length = snprintf(path, MEDIA_STAGE_NAME_MAX, "%s%s", name, owner_suffix);
  return length > 0 && length < MEDIA_STAGE_NAME_MAX;
}

/* Ownership is independent of cache validity. Invalid or obsolete media
 * journals may cause a refetch, but never authorize an overwrite or deletion. */
static int read_owner(MediaStage *stage, const char *path, FileIdentity *record,
                      FileIdentity *identity) {
  uint64_t length;
  FILE *file = media_stage_read_journal(stage, path, record, &length);
  if (!file)
    return missing() ? 0 : -1;
  bool ok = length == sizeof(*identity) &&
            fread(identity, sizeof(*identity), 1, file) == 1;
  fclose(file);
  return ok ? 1 : -1;
}

bool media_asset_identity(MediaStage *stage, const char *name, FileIdentity *identity) {
  char owner[MEDIA_STAGE_NAME_MAX];
  FileIdentity record;
  return owner_path(name, owner) && read_owner(stage, owner, &record, identity) == 1;
}

bool media_asset_reset(MediaStage *stage, const char *name, uint64_t size,
                       FileIdentity *identity) {
  char owner[MEDIA_STAGE_NAME_MAX];
  FileIdentity record;
  if (!owner_path(name, owner))
    return false;
  int owned = read_owner(stage, owner, &record, identity);
  if (owned < 0)
    return false;
  FileHandle file = owned ? media_stage_open_owned(stage, name, identity)
                          : INVALID_FILE_HANDLE;
  if (file == INVALID_FILE_HANDLE) {
    if ((owned && !missing()) ||
        media_stage_create_recorded(stage, name, owner, owned ? &record : NULL,
                                    identity) != 0)
      return false;
    file = media_stage_open_owned(stage, name, identity);
    if (file == INVALID_FILE_HANDLE)
      return false;
  }
  bool ok = media_stage_resize(file, size);
  file_close(file);
  return ok;
}

static FileHandle tool_file(MediaStage *stage, const char *name, bool writable,
                            char path[IPC_MAX_PATH_LEN], FileIdentity *identity) {
  if (!media_asset_identity(stage, name, identity) ||
      !media_stage_file_path(stage, name, identity, path, IPC_MAX_PATH_LEN))
    return INVALID_FILE_HANDLE;
  return media_stage_guard_tool_file(stage, name, identity, writable);
}

int media_asset_remux(Download *d, MediaStage *stage, const char *input,
                      const char *audio, const char *subtitle, const char *language,
                      const char *output, MuxerFormat format,
                      const MuxerTrackMetadata *renditions) {
  char input_path[IPC_MAX_PATH_LEN], audio_path[IPC_MAX_PATH_LEN], output_path[IPC_MAX_PATH_LEN];
  char subtitle_path[IPC_MAX_PATH_LEN];
  FileIdentity identity, output_identity;
  if (stopped(d) || !media_asset_reset(stage, output, 0, &output_identity))
    return -1;
  FileHandle in = tool_file(stage, input, false, input_path, &identity);
  FileHandle second = audio ? tool_file(stage, audio, false, audio_path, &identity)
                           : INVALID_FILE_HANDLE;
  FileHandle caption = subtitle ? tool_file(stage, subtitle, false, subtitle_path, &identity)
                                : INVALID_FILE_HANDLE;
  FileHandle out = tool_file(stage, output, true, output_path, &output_identity);
  int result = -1;
  if (in != INVALID_FILE_HANDLE && (!audio || second != INVALID_FILE_HANDLE) &&
      (!subtitle || caption != INVALID_FILE_HANDLE) && out != INVALID_FILE_HANDLE) {
    DownloadManagerConfig config;
    config_get(&config);
    result = media_remux_native(input_path, audio ? audio_path : NULL,
                                subtitle ? subtitle_path : NULL, language, output_path,
                                format, d,
                             config.transfer_timeout_sec, renditions);
  }
  file_close(out);
  file_close(caption);
  file_close(second);
  file_close(in);
  if (result == 0) {
    out = media_stage_open_owned(stage, output, &output_identity);
    uint64_t size;
    if (out == INVALID_FILE_HANDLE || !file_download_handle_size(out, &size) ||
        size == 0 || !file_download_flush(out))
      result = -1;
    file_close(out);
  }
  return result;
}

bool media_output_path(const char *original, const char *suffix, char *out,
                       size_t capacity) {
  const char *leaf = original;
  for (const char *p = original; *p; ++p)
    if (*p == '/' || *p == '\\')
      leaf = p + 1;
  const char *extension = strrchr(leaf, '.');
  size_t stem = extension ? (size_t)(extension - original) : strlen(original);
  int length = snprintf(out, capacity, "%.*s%s", (int)stem, original, suffix);
  return length > 0 && (size_t)length < capacity;
}

bool media_job_path_allowed(const char *destination, DownloadMediaKind kind) {
  const char *leaf = destination + strlen(destination);
  while (leaf > destination && leaf[-1] != '/' && leaf[-1] != '\\')
    --leaf;
  /* The stage includes the decimal job ID and 32-digit reservation identity. */
  if ((size_t)(leaf - destination) +
      sizeof(".cdm-media-4294967295-00000000000000000000000000000000\\video.mp4-item-4351.dec")
          > IPC_MAX_PATH_LEN)
    return false;
  char companion[IPC_MAX_PATH_LEN];
  if (kind == DOWNLOAD_MEDIA_DASH)
    return media_output_path(destination, ".webm.audio.webm", companion, sizeof(companion)) &&
           cdm_path_download_destination_allowed(companion);
  if (kind == DOWNLOAD_MEDIA_VIDEO) {
    int length = snprintf(companion, sizeof(companion), "%s.audio.webm", destination);
    return length > 0 && (size_t)length < sizeof(companion) &&
           cdm_path_download_destination_allowed(companion);
  }
  return true;
}

int media_publish_assets(Download *d, MediaStage *stage, const char *primary,
                         const char *path, const char *companion,
                         const char *companion_path) {
  DbMediaPublication publication = {.reservation_identity = d->file_identity};
  DbOwnedMedia *out = &publication.output;
  strcpy(publication.reservation, d->dest_path);
  strcpy(publication.primary_name, primary);
  strcpy(out->path, path);
  if (!media_asset_identity(stage, primary, &out->primary_identity))
    return -1;
  if (companion) {
    strcpy(publication.companion_name, companion);
    strcpy(out->companion, companion_path);
    if (!media_asset_identity(stage, companion, &out->companion_identity))
      return -1;
    out->has_companion_identity = true;
  }
  out->has_primary_identity = true;
  dm_mutex_t *mutex = queue_manager_get_mutex();
  dm_mutex_lock(mutex);
  int result = stopped(d) ? -1 : media_publish(d->id, stage, &publication);
  if (result == 0) {
    strcpy(d->dest_path, out->path);
    d->file_identity = out->primary_identity;
    d->media_pending_scan = true;
    d->total_size = out->size;
    d->progress = 1.0f;
    atomic_store(&d->auto_filename, false);
    atomic_store(&d->bytes_downloaded, out->size);
  }
  dm_mutex_unlock(mutex);
  return result == 0 ? 0 : -1;
}

static bool recognized_asset(const char *name) {
  if (strcmp(name, "concat") == 0 || strcmp(name, "remux.mp4") == 0 ||
      strcmp(name, "merged.mp4") == 0 || strcmp(name, "audio.m4a") == 0 ||
      strcmp(name, "captions") == 0 || strcmp(name, "video.mp4") == 0 || strcmp(name, "yt-video.mp4") == 0 ||
      strcmp(name, "yt-audio.m4a") == 0 || strcmp(name, "yt-audio.webm") == 0 ||
      strcmp(name, "yt-merged.mp4") == 0)
    return true;
  const char *prefixes[] = {"hls-item-", "audio.m4a-item-", "video.mp4-item-", "captions-item-"};
  for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
    size_t length = strlen(prefixes[i]);
    if (strncmp(name, prefixes[i], length) == 0) {
      const char *index = name + length;
      size_t digits = strspn(index, "0123456789");
      return digits > 0 && digits <= 4 &&
             (!index[digits] || strcmp(index + digits, ".dec") == 0);
    }
  }
  return false;
}

static void discard_asset(const char *name, void *context) {
  MediaStage *stage = context;
  size_t length = strlen(name);
  FileIdentity record, identity;
  if (length > sizeof(owner_suffix) - 1 &&
      strcmp(name + length - (sizeof(owner_suffix) - 1), owner_suffix) == 0) {
    char asset[MEDIA_STAGE_NAME_MAX];
    memcpy(asset, name, length - (sizeof(owner_suffix) - 1));
    asset[length - (sizeof(owner_suffix) - 1)] = 0;
    if (recognized_asset(asset) && read_owner(stage, name, &record, &identity) == 1 &&
        (media_stage_remove_owned(stage, asset, &identity) == 0 || missing()))
      (void)media_stage_remove_owned(stage, name, &record);
  }
}

void media_close_assets(Download *d, MediaStage *stage, int result) {
  DbMediaPublication publication;
  if (result == 0 || result == -2 ||
      (atomic_load(&d->cancel_requested) &&
       db_load_media_publication(d->id, &publication) == 0))
    media_discard_assets(stage);
  media_stage_close(stage);
  if (result == -2)
    (void)file_download_remove_owned(d->dest_path, &d->file_identity);
}

void media_discard_assets(MediaStage *stage) {
  (void)media_stage_visit(stage, discard_asset, stage);
  const char *journals[] = {"hls.hlsstate", "audio.m4a.hlsstate", "video.mp4.hlsstate", "captions.hlsstate"};
  for (size_t i = 0; i < sizeof(journals) / sizeof(journals[0]); ++i) {
    FileIdentity identity;
    uint64_t size;
    FILE *file = media_stage_read_journal(stage, journals[i], &identity, &size);
    if (file) {
      fclose(file);
      (void)media_stage_remove_owned(stage, journals[i], &identity);
    }
  }
  (void)media_stage_discard_empty(stage);
}

void media_discard_job_assets(uint32_t job, const char *reservation,
                              const FileIdentity *identity) {
  MediaStage *stage = media_stage_reopen_existing(job, reservation, identity);
  if (stage) {
    media_discard_assets(stage);
    media_stage_close(stage);
  }
}
