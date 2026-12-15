// SPDX-License-Identifier: MIT
#include "media_publication.h"
#include "../utils/path.h"

#include <stdlib.h>
#include <string.h>

static const char reservation_backup[] = ".original-reservation";

static bool same_id(const FileIdentity *a, const FileIdentity *b) {
  return a->volume == b->volume && !memcmp(a->id, b->id, sizeof(a->id));
}

static bool file_missing(void) {
  return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
}

static bool restore_stage_file(MediaStage *stage, const char *name,
                               const char *path, const FileIdentity *identity) {
  char stage_path[IPC_MAX_PATH_LEN];
  if (media_stage_file_path(stage, name, identity, stage_path, sizeof(stage_path)))
    return true;
  return file_missing() && media_stage_move(stage, name, path, identity, false) == 0;
}

static bool rollback(uint32_t job, MediaStage *stage, const DbMediaPublication *p) {
  const DbOwnedMedia *out = &p->output;
  if ((out->has_companion_identity &&
       !restore_stage_file(stage, p->companion_name, out->companion, &out->companion_identity)) ||
      !restore_stage_file(stage, p->primary_name, out->path, &out->primary_identity))
    return false;
  uint64_t length;
  if (!file_download_size_owned(p->reservation, &p->reservation_identity, &length)) {
    if (!file_missing() || media_stage_move(stage, reservation_backup, p->reservation,
                                            &p->reservation_identity, true) != 0)
      return false;
  } else if (length != 0) {
    return false;
  }
  return db_delete_media_publication(job) == 0;
}

static bool retire_reservation(MediaStage *stage, const FileIdentity *identity) {
  return media_stage_remove_owned(stage, reservation_backup, identity) == 0 || file_missing();
}

static bool file_lengths_match(const DbOwnedMedia *out) {
  uint64_t primary = 0, companion = 0;
  return file_download_size_owned(out->path, &out->primary_identity, &primary) &&
      (!out->has_companion_identity ||
       file_download_size_owned(out->companion, &out->companion_identity, &companion)) &&
      primary && primary <= out->size && companion == out->size - primary;
}

int media_recover_publication(uint32_t job, DbOwnedMedia *out) {
  DbMediaPublication p;
  int pending = db_load_media_publication(job, &p);
  if (pending <= 0)
    return pending;
  if (!out || db_get_owned_media(job, out) || !out->has_primary_identity)
    return -1;

  MediaStage *stage = media_stage_reopen(job, p.reservation, &p.reservation_identity);
  if (!stage)
    return -1;
  int result = -1;
  if (same_id(&p.output.primary_identity, &out->primary_identity)) {
    if (p.output.size == out->size &&
        p.output.has_companion_identity == out->has_companion_identity &&
        (!out->has_companion_identity ||
         same_id(&p.output.companion_identity, &out->companion_identity)) &&
        file_lengths_match(out) && retire_reservation(stage, &p.reservation_identity)) {
      /* Nonempty directories can still contain the engine's resume files. */
      (void)media_stage_discard_empty(stage);
      memcpy(out->scan_error, p.output.scan_error, sizeof(out->scan_error));
      result = 1;
    }
  } else if (same_id(&p.reservation_identity, &out->primary_identity) &&
             strcmp(p.reservation, out->path) == 0 && rollback(job, stage, &p)) {
    result = 0;
  }
  media_stage_close(stage);
  return result;
}

static bool flush_staged(MediaStage *stage, const char *name,
                         const FileIdentity *identity, uint64_t *size) {
  FileHandle file = media_stage_open_owned(stage, name, identity);
  if (file == INVALID_FILE_HANDLE)
    return false;
  bool ok = file_download_handle_size(file, size) && *size > 0 &&
            file_download_flush(file);
  file_close(file);
  return ok;
}

static int publish_unique(uint32_t job, MediaStage *stage, DbMediaPublication *p,
                          const char *name, char path[IPC_MAX_PATH_LEN],
                          const FileIdentity *identity) {
  char desired[IPC_MAX_PATH_LEN];
  strcpy(desired, path);
  for (unsigned attempt = 0; attempt < 32; ++attempt) {
    int result = media_stage_move(stage, name, path, identity, true);
    if (result != -2)
      return result;
    char next[IPC_MAX_PATH_LEN];
    if (!path_make_unique(desired, next, sizeof(next)) || strcmp(next, path) == 0)
      return -1;
    strcpy(path, next);
    if (db_save_media_publication(job, p) != 0)
      return -1;
  }
  return -1;
}

#ifdef CDM_ENABLE_TEST_FAILPOINTS
static bool interrupt_publication(const char *point) {
  const char *value = getenv("CDM_TEST_MEDIA_PUBLISH");
  return value && strcmp(value, point) == 0;
}
#else
static bool interrupt_publication(const char *point) {
  (void)point;
  return false;
}
#endif

int media_publish(uint32_t job, MediaStage *stage, DbMediaPublication *p) {
  if (!stage || !p || !memchr(p->reservation, 0, sizeof(p->reservation)) ||
      !memchr(p->primary_name, 0, sizeof(p->primary_name)) ||
      !memchr(p->companion_name, 0, sizeof(p->companion_name)) ||
      !memchr(p->output.path, 0, sizeof(p->output.path)) ||
      !memchr(p->output.companion, 0, sizeof(p->output.companion)))
    return -1;
  DbOwnedMedia *out = &p->output;
  DbMediaPublication existing;
  uint64_t reservation_size, primary = 0, companion = 0;
  if (same_id(&p->reservation_identity, &out->primary_identity) ||
      (out->has_companion_identity &&
       (same_id(&out->primary_identity, &out->companion_identity) ||
        same_id(&p->reservation_identity, &out->companion_identity))) ||
      db_load_media_publication(job, &existing) != 0 ||
      !file_download_size_owned(p->reservation, &p->reservation_identity, &reservation_size) ||
      reservation_size != 0 || !media_stage_public_path_allowed(stage, out->path) ||
      (out->has_companion_identity && !media_stage_public_path_allowed(stage, out->companion)) ||
      !flush_staged(stage, p->primary_name, &out->primary_identity, &primary) ||
      (out->has_companion_identity &&
       !flush_staged(stage, p->companion_name, &out->companion_identity, &companion)) ||
      primary > INT64_MAX || companion > (uint64_t)INT64_MAX - primary)
    return -1;
  out->size = primary + companion;
  if (db_save_media_publication(job, p) != 0)
    return -1;
  if (interrupt_publication("prepared"))
    return -2;
  if (media_stage_move(stage, reservation_backup, p->reservation,
                       &p->reservation_identity, false) != 0 ||
      publish_unique(job, stage, p, p->primary_name, out->path, &out->primary_identity) != 0)
    goto failed;
  if (interrupt_publication("primary"))
    return -2;
  if ((out->has_companion_identity &&
       publish_unique(job, stage, p, p->companion_name, out->companion,
                      &out->companion_identity) != 0) ||
      !file_lengths_match(out) || db_complete_media_outputs_owned(job, out) != 0)
    goto failed;
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  if (interrupt_publication("crash-committed"))
    TerminateProcess(GetCurrentProcess(), 33);
#endif
  if (interrupt_publication("committed"))
    return -2;
  return retire_reservation(stage, &p->reservation_identity) ? 0 : -1;

failed:
  (void)rollback(job, stage, p);
  return -1;
}
