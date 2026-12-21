#include "../src/core/queue_manager.h"
#include "../src/engine/engine_runner.h"
#include "../src/engine/hls.h"
#include "../src/engine/http_download.h"
#include "../src/persistence/db.h"
#include "../src/platform/curl_client.h"
#include "../src/platform/file_io.h"
#include "../src/utils/config.h"
#include <criterion/criterion.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <stdint.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fallback_scenario;
static int fallback_call;
static bool filename_scenario;
static bool validator_scenario;
static int hls_result = -1;
static const uint64_t fallback_size = 4ULL * 1024ULL * 1024ULL;

static void fill_file(FileHandle file, char value, uint64_t length) {
  char block[4096];
  memset(block, value, sizeof(block));
  for (uint64_t offset = 0; offset < length; offset += sizeof(block))
    cr_assert_eq(file_pwrite(file, block, sizeof(block), offset), 0);
}

/* Keep this coordinator unit test isolated from the real HLS/curl backend.
 * The process-restart HTTP fixture tests the full HLS implementation. */
static int hls_calls;
int __wrap_hls_run_download(Download *d) {
  cr_assert_eq(d->media_kind, DOWNLOAD_MEDIA_HLS);
  hls_calls++;
  return hls_result;
}
void __wrap_hls_discard_state(const char *destination) { (void)destination; }
void __wrap_dash_discard_state(const char *destination) { (void)destination; }

Test(engine_runner, hls_dispatch_preserves_lost_context_guard) {
  Download d = {.media_kind = DOWNLOAD_MEDIA_HLS};
  hls_calls = 0;
  cr_assert_eq(engine_run_download(&d), -1);
  cr_assert_eq(hls_calls, 1);
  d.requires_browser_context = true;
  cr_assert_eq(engine_run_download(&d), -5);
  cr_assert_eq(hls_calls, 1);
}

Test(engine_runner, retired_site_jobs_do_not_start_an_external_tool) {
  Download d = {.site_grab = true, .requires_browser_context = true};
  cr_assert_eq(engine_run_download(&d), -8);
}

int __wrap_dash_run_download(Download *d) { cr_assert_eq(d->media_kind, DOWNLOAD_MEDIA_DASH); return -7; }
Test(engine_runner, dash_dispatch_preserves_lost_context_guard) {
 Download d = {.media_kind = DOWNLOAD_MEDIA_DASH};
 cr_assert_eq(engine_run_download(&d), -7); d.requires_browser_context = true;
 cr_assert_eq(engine_run_download(&d), -5);
}
/* Exercise the coordinator with an HTTP fixture that supplies just headers and
 * bytes. Loopback integration tests drive the actual libcurl transfer. */
int __wrap_http_download_run(Download *d, const RequestContext *request,
                             FileHandle file, ByteInterval *complete, size_t count,
                             HttpPrepareOutput prepare) {
  (void)request;
  cr_assert_eq(file, INVALID_FILE_HANDLE);
  cr_assert_eq(count, 0);
  free(complete);

  FileInfo info = {.total_size = fallback_scenario ? fallback_size : 1000};
  if (filename_scenario)
    strcpy(info.content_disposition, "attachment; filename=\"server-name.bin\"");
  if (validator_scenario) {
    strcpy(info.etag, "\"version-1\"");
    strcpy(info.last_modified, "Wed, 21 Oct 2015 07:28:00 GMT");
  }
  int result = prepare(d, &info, &file);
  if (result != 0)
    return result;
  if (fallback_scenario && ++fallback_call == 1) {
    fill_file(file, 'B', 4096);
    file_close(file);
    atomic_store(&d->bytes_downloaded, 4096);
    return -1;
  }
  if (fallback_scenario)
    fill_file(file, 'Z', fallback_size);
  file_close(file);
  atomic_store(&d->bytes_downloaded, info.total_size);
  return 0;
}

/* Setup / teardown */
static void setup_engine_test(void) {
  fallback_scenario = 0;
  fallback_call = 0;
  filename_scenario = false;
  validator_scenario = false;
  hls_result = -1;
  setenv("DOWNLOADMGR_ROOT", "/tmp", 1);
  db_init(":memory:"); // use in‑memory DB to avoid "out of memory" errors
}

Test(engine_runner, scanner_blocks_and_quarantines_primary_and_companion) {
  char dir[] = "/tmp/cdm-engine-scan-XXXXXX";
  cr_assert_not_null(mkdtemp(dir));
  char script[256], primary[256], companion[256], config_path[256];
  int n = snprintf(script, sizeof(script), "%s/scanner", dir);
  cr_assert_geq(n, 0); cr_assert_lt((size_t)n, sizeof(script));
  n = snprintf(primary, sizeof(primary), "%s/video.ts", dir);
  cr_assert_geq(n, 0); cr_assert_lt((size_t)n, sizeof(primary));
  n = snprintf(companion, sizeof(companion), "%s/audio.aac", dir);
  cr_assert_geq(n, 0); cr_assert_lt((size_t)n, sizeof(companion));
  n = snprintf(config_path, sizeof(config_path), "%s/config.toml", dir);
  cr_assert_geq(n, 0); cr_assert_lt((size_t)n, sizeof(config_path));
  FILE *fp = fopen(script, "wb");
  cr_assert_not_null(fp);
  cr_assert_geq(fputs("#!/bin/sh\nexit 7\n", fp), 0);
  cr_assert_eq(fclose(fp), 0);
  cr_assert_eq(chmod(script, 0700), 0);
  fp = fopen(config_path, "wb");
  cr_assert_not_null(fp);
  cr_assert_geq(fprintf(fp, "[security]\nscanner_command = \"%s\"\n", script), 0);
  cr_assert_eq(fclose(fp), 0);
  config_init(config_path);
  unlink(config_path);
  fp = fopen(primary, "wb"); cr_assert_not_null(fp);
  cr_assert_geq(fputs("video", fp), 0); cr_assert_eq(fclose(fp), 0);
  fp = fopen(companion, "wb"); cr_assert_not_null(fp);
  cr_assert_geq(fputs("audio", fp), 0); cr_assert_eq(fclose(fp), 0);
  Download d = {.id = 900, .media_kind = DOWNLOAD_MEDIA_HLS};
  strcpy(d.url, "http://127.0.0.1/media");
  strcpy(d.dest_path, primary);
  cr_assert_eq(db_insert_download(d.id, d.url, primary, NULL), 0);
  cr_assert_eq(db_complete_media_outputs(d.id, primary, companion, 10), 0);
  hls_result = 0;
  cr_assert_eq(engine_run_download(&d), -6);
  cr_assert_neq(access(primary, F_OK), 0);
  cr_assert_neq(access(companion, F_OK), 0);
  cr_assert_neq(access(d.dest_path, F_OK), -1);
  char stored_companion[1024];
  cr_assert_eq(db_get_companion_path(d.id, stored_companion,
                                     sizeof(stored_companion)), 0);
  cr_assert_neq(access(stored_companion, F_OK), -1);
  DbDownloadRow rows[1] = {0};
  cr_assert_eq(db_list_all_downloads(rows, 1), 1);
  cr_assert_str_eq(rows[0].dest_path, d.dest_path);
  unlink(d.dest_path); unlink(stored_companion);
  n = snprintf(primary, sizeof(primary), "%s/.quarantine", dir);
  cr_assert_geq(n, 0); cr_assert_lt((size_t)n, sizeof(primary));
  rmdir(primary); unlink(script); rmdir(dir);
}

static void teardown_engine_test(void) {
  db_close();
}

TestSuite(engine_runner, .init = setup_engine_test,
          .fini = teardown_engine_test);

Test(engine_runner, run_success) {
  Download d = {0};
  strcpy(d.url, "http://127.0.0.1/file");
  snprintf(d.dest_path, sizeof(d.dest_path), "/tmp/cdm-engine-success-%ld.bin",
           (long)getpid());
  unlink(d.dest_path);

  cr_assert_eq(db_insert_download(d.id, d.url, d.dest_path, NULL), 0);
  int rc = engine_run_download(&d);
  cr_assert_eq(rc, 0, "engine_run_download should return 0 on success");

  uint64_t size = file_get_size(d.dest_path);
  cr_assert_eq(size, 1000, "Output file should be 1000 bytes");
  unlink(d.dest_path);
}

Test(engine_runner, renames_automatic_destination_after_probe) {
  char dir[128];
  snprintf(dir, sizeof(dir), "/tmp/cdm-auto-name-%ld", (long)getpid());
  cr_assert_eq(mkdir(dir, 0700), 0);
  Download d = {.id = 77, .auto_filename = true, .reserved_file = true};
  strcpy(d.url, "http://127.0.0.1/download.php?id=5");
  snprintf(d.dest_path, sizeof(d.dest_path), "%s/download.php", dir);
  cr_assert_eq(file_preallocate(d.dest_path, 0), 0);
  cr_assert_eq(db_insert_download(d.id, d.url, d.dest_path, NULL), 0);
  filename_scenario = true;

  cr_assert_eq(engine_run_download(&d), 0);
  char expected[256];
  snprintf(expected, sizeof(expected), "%s/server-name.bin", dir);
  cr_assert_str_eq(d.dest_path, expected);
  cr_assert(!atomic_load(&d.auto_filename));
  cr_assert_eq(file_get_size(expected), 1000);
  char old[256];
  snprintf(old, sizeof(old), "%s/download.php", dir);
  cr_assert_neq(access(old, F_OK), 0);
  DbDownloadRow rows[1] = {0};
  cr_assert_eq(db_list_all_downloads(rows, 1), 1);
  cr_assert_str_eq(rows[0].dest_path, expected);
  unlink(expected);
  rmdir(dir);
}

Test(engine_runner, keeps_explicit_destination_after_probe) {
  char dir[128];
  snprintf(dir, sizeof(dir), "/tmp/cdm-explicit-name-%ld", (long)getpid());
  cr_assert_eq(mkdir(dir, 0700), 0);
  Download d = {.id = 78, .reserved_file = true};
  strcpy(d.url, "http://127.0.0.1/download.php?id=5");
  snprintf(d.dest_path, sizeof(d.dest_path), "%s/chosen.bin", dir);
  cr_assert_eq(file_preallocate(d.dest_path, 0), 0);
  cr_assert_eq(db_insert_download(d.id, d.url, d.dest_path, NULL), 0);
  filename_scenario = true;

  cr_assert_eq(engine_run_download(&d), 0);
  char chosen[256];
  snprintf(chosen, sizeof(chosen), "%s/chosen.bin", dir);
  cr_assert_str_eq(d.dest_path, chosen);
  cr_assert_eq(file_get_size(chosen), 1000);
  unlink(chosen);
  rmdir(dir);
}

Test(engine_runner, stores_probe_validators) {
  Download d = {.id = 79};
  strcpy(d.url, "http://127.0.0.1/file.bin");
  snprintf(d.dest_path, sizeof(d.dest_path), "/tmp/cdm-validator-%ld.bin",
           (long)getpid());
  unlink(d.dest_path);
  cr_assert_eq(db_insert_download(d.id, d.url, d.dest_path, NULL), 0);
  validator_scenario = true;

  cr_assert_eq(engine_run_download(&d), 0);
  cr_assert_str_eq(d.etag, "\"version-1\"");
  cr_assert_str_eq(d.last_modified, "Wed, 21 Oct 2015 07:28:00 GMT");
  unlink(d.dest_path);
}

Test(engine_runner, fills_claimed_file) {
  char path[128];
  snprintf(path, sizeof(path), "/tmp/test_engine_claimed_%ld", (long)getpid());
  unlink(path);
  cr_assert_eq(file_preallocate(path, 0), 0);
  cr_assert_eq(file_preallocate_reserved(path, 1000), 0);
  cr_assert_eq(file_get_size(path), 1000);
  unlink(path);
}

Test(engine_runner, invalid_url) {
  Download d = {0};
  strcpy(d.url, "ftp://invalid");
  strcpy(d.dest_path, "/tmp/cdm-invalid-url-never-created");

  int rc = engine_run_download(&d);
  cr_assert_eq(rc, -1, "Invalid URL should return -1");
}

Test(engine_runner, missing_resume_file_is_terminal_and_clears_ranges) {
  Download d = {0};
  d.id = 123;
  strcpy(d.url, "http://example.com/missing");
  strcpy(d.dest_path, "/tmp/cdm-missing-resume-file");
  unlink(d.dest_path);
  d.chunk_count = 1;
  d.total_size = 1000;
  d.chunks[0] = (DownloadChunk){0, 999, 400};
  atomic_store(&d.bytes_downloaded, 400);

  cr_assert_eq(engine_run_download(&d), -4);
  cr_assert_eq(d.chunk_count, 0);
  cr_assert_eq(d.total_size, 0);
  cr_assert_eq(atomic_load(&d.bytes_downloaded), 0);
}

Test(engine_runner, failed_unvalidated_stream_restarts_with_a_reset_output) {
  fallback_scenario = 1;
  Download d = {0};
  d.id = 88;
  strcpy(d.url, "http://127.0.0.1/fallback.bin");
  snprintf(d.dest_path, sizeof(d.dest_path), "/tmp/cdm-engine-fallback-%ld.bin",
           (long)getpid());
  unlink(d.dest_path);
  cr_assert_eq(db_insert_download(d.id, d.url, d.dest_path, NULL), 0);

  cr_assert_eq(engine_run_download(&d), -1);
  cr_assert_eq(fallback_call, 1);
  cr_assert_eq(d.chunk_count, 0);
  DbChunkRow chunks[QM_MAX_CHUNKS];
  cr_assert_eq(db_load_chunks(d.id, chunks, QM_MAX_CHUNKS), 0);
  char partial[sizeof(d.dest_path)];
  cr_assert(file_download_partial_path(d.dest_path, d.id, partial, sizeof(partial)));
  cr_assert_eq(access(partial, F_OK), 0);
  cr_assert_neq(access(d.dest_path, F_OK), 0);

  cr_assert_eq(engine_run_download(&d), 0);
  cr_assert_eq(fallback_call, 2);
  cr_assert_eq(file_get_size(d.dest_path), fallback_size);
  int fd = open(d.dest_path, O_RDONLY);
  cr_assert_geq(fd, 0);
  char block[4096], expected[4096];
  memset(expected, 'Z', sizeof(expected));
  for (uint64_t offset = 0; offset < fallback_size; offset += sizeof(block)) {
    cr_assert_eq(pread(fd, block, sizeof(block), (off_t)offset),
                 (ssize_t)sizeof(block));
    cr_assert_eq(memcmp(block, expected, sizeof(block)), 0);
  }
  close(fd);
  unlink(d.dest_path);
}

Test(engine_runner, retains_the_output_when_checkpoint_delete_fails) {
  char db_path[] = "/tmp/cdm-checkpoint-db-XXXXXX";
  char output[] = "/tmp/cdm-checkpoint-output-XXXXXX";
  int database = mkstemp(db_path);
  int writer = mkstemp(output);
  cr_assert_geq(database, 0);
  cr_assert_geq(writer, 0);
  cr_assert_eq(close(database), 0);
  cr_assert_eq(write(writer, "old-data", 8), 8);
  cr_assert_eq(close(writer), 0);
  cr_assert_eq(db_init(db_path), 0);
  Download d = {.id = 90, .reserved_file = true, .chunk_count = 1, .total_size = 8};
  strcpy(d.url, "http://localhost/file");
  strcpy(d.dest_path, output);
  d.chunks[0] = (DownloadChunk){0, 7, 8};
  cr_assert_eq(db_insert_reserved_download(d.id, d.url, output, NULL), 0);
  cr_assert_eq(db_insert_chunk(d.id, 0, 7), 0);
  cr_assert_eq(db_update_chunk_progress(d.id, 0, 8), 0);
  sqlite3 *connection = NULL;
  cr_assert_eq(sqlite3_open(db_path, &connection), SQLITE_OK);
  cr_assert_eq(sqlite3_exec(connection,
      "CREATE TRIGGER test_reject_delete BEFORE DELETE ON chunks "
      "BEGIN SELECT RAISE(ABORT, 'checkpoint delete failed'); END;",
      NULL, NULL, NULL), SQLITE_OK);
  sqlite3_close(connection);

  int result = engine_run_download(&d);
  DbChunkRow saved;
  int rows = db_load_chunks(d.id, &saved, 1);
  char partial[sizeof(d.dest_path)];
  cr_assert(file_download_partial_path(output, d.id, partial, sizeof(partial)));
  FILE *stream = fopen(partial, "rb");
  cr_assert_not_null(stream);
  char bytes[9] = {0};
  size_t length = fread(bytes, 1, 8, stream);
  fclose(stream);
  db_close();
  unlink(partial);
  unlink(db_path);
  cr_assert_eq(result, -1);
  cr_assert_eq(rows, 1);
  cr_assert_eq(saved.bytes_done, 8);
  cr_assert_eq(length, 8);
  cr_assert_str_eq(bytes, "old-data");
}
