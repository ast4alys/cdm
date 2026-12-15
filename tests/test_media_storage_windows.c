// SPDX-License-Identifier: MIT
#include "../src/engine/engine_runner.h"
#include "../src/engine/media_publication.h"
#include "../src/utils/config.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "line %d: %s (Windows error %lu)\n", __LINE__, #expr, GetLastError()); \
    exit(1); \
  } \
} while (0)

static char root[IPC_MAX_PATH_LEN], database[IPC_MAX_PATH_LEN], mode[32];

static void path(char out[IPC_MAX_PATH_LEN], const char *leaf) {
  int length = snprintf(out, IPC_MAX_PATH_LEN, "%s\\%s", root, leaf);
  CHECK(length > 0 && length < IPC_MAX_PATH_LEN);
}

static void sql(const char *statement) {
  sqlite3 *db = NULL;
  CHECK(sqlite3_open(database, &db) == SQLITE_OK);
  CHECK(sqlite3_exec(db, statement, NULL, NULL, NULL) == SQLITE_OK);
  CHECK(sqlite3_close(db) == SQLITE_OK);
}

static void expect_database_state(const char *query, const char *expected) {
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  CHECK(sqlite3_open(database, &db) == SQLITE_OK);
  CHECK(sqlite3_prepare_v2(db, query, -1, &stmt, NULL) == SQLITE_OK);
  CHECK(sqlite3_step(stmt) == SQLITE_ROW);
  CHECK(strcmp((const char *)sqlite3_column_text(stmt, 0), expected) == 0);
  sqlite3_finalize(stmt);
  CHECK(sqlite3_close(db) == SQLITE_OK);
}

static void expect_bytes(const char *output, const char *expected) {
  char *data = file_read_bounded(output, 100);
  CHECK(data && strcmp(data, expected) == 0);
  free(data);
}

static void make_stage_file(MediaStage *stage, const char *name,
                            FileIdentity *id, const char *data) {
  CHECK(media_stage_create(stage, name, id) == 0);
  FileHandle writer = media_stage_open_owned(stage, name, id);
  CHECK(writer != INVALID_FILE_HANDLE);
  CHECK(file_pwrite(writer, data, strlen(data), 0) == 0);
  file_close(writer);
}

static MediaStage *prepare(DbMediaPublication *p) {
  path(p->reservation, "video.mp4");
  memcpy(p->output.path, p->reservation, sizeof(p->output.path));
  path(p->output.companion, "companion.aac");
  memcpy(p->primary_name, "video.tmp", sizeof("video.tmp"));
  memcpy(p->companion_name, "audio.tmp", sizeof("audio.tmp"));
  RequestOptions request = {.media_kind = DOWNLOAD_MEDIA_HLS, .browser_context = true};
  CHECK(file_download_reserve(p->reservation, 0, &p->reservation_identity) == 0);
  CHECK(db_insert_owned_download(1, "https://example.invalid/media.m3u8",
                                 p->reservation, &request, false,
                                 &p->reservation_identity) == 0);
  CHECK(db_update_status(1, "ACTIVE") == 0);
  MediaStage *stage = media_stage_open(1, p->reservation, &p->reservation_identity);
  CHECK(stage);
  CHECK(!media_stage_open(1, p->reservation, &p->reservation_identity));
  CHECK(GetLastError() == ERROR_SHARING_VIOLATION);
  CHECK(!media_stage_open(2, p->reservation, &(FileIdentity){0}));
  make_stage_file(stage, p->primary_name, &p->output.primary_identity, "video");
  make_stage_file(stage, p->companion_name, &p->output.companion_identity, "audio");
  p->output.has_primary_identity = p->output.has_companion_identity = true;
  return stage;
}

static void check_storage(MediaStage *stage) {
  FileIdentity id, old_journal, new_journal;
  CHECK(media_stage_create(stage, "../bad", &id) == -1);
  CHECK(media_stage_create(stage, "large", &id) == 0);
  FileIdentity unexpected;
  CHECK(media_stage_create(stage, "large", &unexpected) == -2);
  const uint64_t offset = (UINT64_C(4) << 30) + 9;
  FileHandle writer = media_stage_open_owned(stage, "large", &id);
  CHECK(writer != INVALID_FILE_HANDLE);
  CHECK(media_stage_resize(writer, offset + 7));
  CHECK(file_pwrite(writer, "x", 1, offset) == 0);
  CHECK(file_download_flush(writer));
  CHECK(media_stage_resize(writer, offset + 1));
  file_close(writer);
  uint64_t length;
  FILE *read = media_stage_read_owned(stage, "large", &id, &length);
  CHECK(read && length == offset + 1 && _fseeki64(read, (int64_t)offset, SEEK_SET) == 0);
  CHECK(fgetc(read) == 'x' && fclose(read) == 0);
  CHECK(media_stage_remove_owned(stage, "large", &id) == 0);
  CHECK(media_stage_write_journal(stage, "state.json", NULL, "old", 3, &old_journal) == 0);
  CHECK(media_stage_write_journal(stage, "state.json", NULL, "other", 5, &new_journal) == -2);
  CHECK(media_stage_write_journal(stage, "state.json", &old_journal, "new", 3, &new_journal) == 0);
  FileIdentity discovered;
  CHECK((read = media_stage_read_journal(stage, "state.json", &discovered, &length)));
  CHECK(length == 3 && fclose(read) == 0 && !memcmp(&new_journal, &discovered, sizeof(discovered)));
  CHECK(!media_stage_read_owned(stage, "state.json", &old_journal, &length));
  CHECK(GetLastError() == ERROR_FILE_INVALID);
  CHECK(media_stage_remove_owned(stage, "state.json", &old_journal) == -1);
  char journal[IPC_MAX_PATH_LEN];
  CHECK(media_stage_file_path(stage, "state.json", &new_journal, journal, sizeof(journal)));
  expect_bytes(journal, "new");
  CHECK(media_stage_remove_owned(stage, "state.json", &new_journal) == 0);
}

static void restart(void) {
  db_close();
  CHECK(db_init(database) == 0);
}

static void check_rollback(DbMediaPublication *p, MediaStage *stage) {
  bool conflict = strcmp(mode, "conflict") == 0;
  if (conflict)
    path(p->output.path, "different.mp4");
  if (strcmp(mode, "sql") == 0) {
    sql("CREATE TRIGGER reject_media BEFORE UPDATE OF windows_companion_identity ON downloads "
        "BEGIN SELECT RAISE(ABORT, 'fixture'); END");
    CHECK(media_publish(1, stage, p) == -1);
    sql("DROP TRIGGER reject_media");
  } else if (strcmp(mode, "locked") == 0) {
    FileIdentity id;
    FileHandle lock = file_download_guard_output(p->reservation, &p->reservation_identity, &id);
    CHECK(lock != INVALID_FILE_HANDLE);
    CHECK(media_publish(1, stage, p) == -1);
    file_close(lock);
  } else {
    CHECK(_putenv_s("CDM_TEST_MEDIA_PUBLISH", conflict ? "primary" : mode) == 0);
    CHECK(media_publish(1, stage, p) == -2);
    CHECK(_putenv_s("CDM_TEST_MEDIA_PUBLISH", "") == 0);
  }
  media_stage_close(stage);
  restart();
  DbOwnedMedia output;
  if (conflict) {
    CHECK(file_write_replace(p->reservation, "unrelated", 9));
    CHECK(media_recover_publication(1, &output) == -1);
    expect_bytes(p->reservation, "unrelated");
    CHECK(file_remove(p->reservation) == 0);
  }
  CHECK(media_recover_publication(1, &output) == 0);
  uint64_t length;
  CHECK(file_download_size_owned(p->reservation, &p->reservation_identity, &length) && length == 0);
  CHECK(!file_path_exists(p->output.companion));
  CHECK(!conflict || !file_path_exists(p->output.path));
  expect_database_state("SELECT status FROM downloads WHERE id=1", "ACTIVE");
  stage = media_stage_open(1, p->reservation, &p->reservation_identity);
  CHECK(stage);
  CHECK(media_stage_remove_owned(stage, p->primary_name, &p->output.primary_identity) == 0);
  CHECK(media_stage_remove_owned(stage, p->companion_name, &p->output.companion_identity) == 0);
  CHECK(media_stage_discard_empty(stage));
  media_stage_close(stage);
}

static void check_committed(DbMediaPublication *p, MediaStage *stage) {
  bool collision = strcmp(mode, "collision") == 0;
  char original_companion[IPC_MAX_PATH_LEN];
  memcpy(original_companion, p->output.companion, sizeof(original_companion));
  if (collision)
    CHECK(file_write_replace(p->output.companion, "unrelated", 9));
  CHECK(_putenv_s("CDM_TEST_MEDIA_PUBLISH", "committed") == 0);
  CHECK(media_publish(1, stage, p) == -2);
  CHECK(_putenv_s("CDM_TEST_MEDIA_PUBLISH", "") == 0);
  media_stage_close(stage);
  restart();
  if (collision) {
    CHECK(strstr(p->output.companion, "companion(1).aac"));
    expect_bytes(original_companion, "unrelated");
  }
  DbOwnedMedia output;
  CHECK(media_recover_publication(1, &output) == 1);
  CHECK(strcmp(output.path, p->output.path) == 0 && output.size == 10);
  CHECK(strcmp(output.companion, p->output.companion) == 0 && output.has_companion_identity);
  expect_bytes(output.path, "video");
  expect_bytes(output.companion, "audio");
  expect_database_state("SELECT status FROM downloads WHERE id=1", "ACTIVE");
  if (strcmp(mode, "replaced") == 0) {
    CHECK(file_download_remove_owned(output.companion, &output.companion_identity) == 0);
    CHECK(file_write_replace(output.companion, "other", 5));
    CHECK(media_recover_publication(1, &output) == -1);
    expect_bytes(p->output.companion, "other");
    return;
  }
  CHECK(db_restore_queue() == 0);
  Download *d = queue_manager_find_by_id(1);
  CHECK(d && d->status == DOWNLOAD_QUEUED && d->media_pending_scan && !d->request);
  if (strcmp(mode, "scanner") == 0) {
    CHECK(engine_run_download(d) == -6);
    CHECK(db_get_owned_media(1, &output) == 0 && output.has_companion_identity);
    CHECK(strstr(output.path, "\\.quarantine\\") && strstr(output.companion, "\\.quarantine\\"));
    expect_bytes(output.path, "video");
    expect_bytes(output.companion, "audio");
    CHECK(engine_run_download(d) == -6);
    expect_database_state("SELECT scan_error FROM windows_media_publications WHERE download_id=1",
                          "Blocked by scanner");
  } else {
    CHECK(engine_run_download(d) == 0);
    expect_database_state("SELECT status FROM downloads WHERE id=1", "ACTIVE");
    CHECK(db_update_status(1, "DONE") == 0);
    CHECK(db_load_media_publication(1, p) == 0);
  }
}

int wmain(int argc, wchar_t **argv) {
  CHECK(argc == 3);
  CHECK(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[1], -1,
                             root, sizeof(root), NULL, NULL));
  CHECK(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[2], -1,
                             mode, sizeof(mode), NULL, NULL));
  CHECK(_wputenv_s(L"DOWNLOADMGR_ROOT", argv[1]) == 0);
  char config[IPC_MAX_PATH_LEN];
  path(config, "config.toml");
  config_init(config);
  path(database, "test.db");
  CHECK(db_init(database) == 0);
  DbMediaPublication publication = {0};
  if (strncmp(mode, "recover-", 8) == 0) {
    DbOwnedMedia output;
    CHECK(db_load_media_publication(1, &publication) == 1);
    bool committed = strcmp(mode, "recover-committed") == 0;
    CHECK(media_recover_publication(1, &output) == (committed ? 1 : 0));
    expect_database_state("SELECT status FROM downloads WHERE id=1", "ACTIVE");
    if (committed) {
      expect_bytes(output.path, "video");
      expect_bytes(output.companion, "audio");
    } else {
      uint64_t length;
      CHECK(file_download_size_owned(publication.reservation,
                                     &publication.reservation_identity, &length) && !length);
      CHECK(!file_path_exists(publication.output.companion));
    }
    db_close();
    return 0;
  }
  MediaStage *stage = prepare(&publication);
  if (strncmp(mode, "crash-", 6) == 0) {
    CHECK(_putenv_s("CDM_TEST_MEDIA_PUBLISH", mode + 6) == 0);
    CHECK(media_publish(1, stage, &publication) == -2);
    TerminateProcess(GetCurrentProcess(), 33);
    return 1;
  }
  if (strcmp(mode, "prepared") == 0)
    check_storage(stage);
  if (strcmp(mode, "committed") == 0 || strcmp(mode, "collision") == 0 ||
      strcmp(mode, "replaced") == 0 || strcmp(mode, "scanner") == 0)
    check_committed(&publication, stage);
  else
    check_rollback(&publication, stage);
  db_close();
  return 0;
}
