// SPDX-License-Identifier: MIT
#include "../src/core/queue_manager.h"
#include "../src/engine/engine_runner.h"
#include "../src/persistence/db.h"
#include "../src/platform/file_io.h"
#include "../src/platform/ipc_protocol.h"
#include "../src/utils/config.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int run(int argc, char **argv) {
  if (argc != 5 && argc != 6)
    return 2;
  config_init(argv[4]);
  if (db_init(argv[3]) != 0)
    return 3;
  if (db_restore_queue() != 0)
    return 6;
  Download *d = queue_manager_find_by_id(1);
  if (!d) {
    RequestOptions options = {0};
    const char *cover = getenv("CDM_TEST_MEDIA_COVER_BASE64");
    if (cover)
      snprintf(options.media_cover_base64, sizeof(options.media_cover_base64), "%s", cover);
    options.media_kind = argc == 6 && strncmp(argv[5], "dash", 4) == 0
                             ? DOWNLOAD_MEDIA_DASH
                             : DOWNLOAD_MEDIA_HLS;
    if (argc == 6 && (strncmp(argv[5], "dash:", 5) == 0 || strncmp(argv[5], "hls:", 4) == 0))
      snprintf(options.site_format_id, sizeof(options.site_format_id), "%s", strchr(argv[5], ':') + 1);

    if (argc == 6 && (strcmp(argv[5], "context") == 0 ||
                      strcmp(argv[5], "dash-context") == 0)) {
      options.browser_context = true;
      strcpy(options.cookie, "synthetic=1");
    }
    if (argc == 6 && strcmp(argv[5], "bad-sha") == 0)
      memset(options.expected_sha256, '0', 64);
    uint32_t id = queue_manager_add(argv[1], argv[2], &options);
#ifdef _WIN32
    FileIdentity identity;
    if (!id || file_download_reserve(argv[2], 0, &identity) != 0 ||
        db_insert_owned_download(id, argv[1], argv[2], &options, false, &identity) != 0)
      return 4;
#else
    if (!id || file_preallocate(argv[2], 0) != 0 ||
        db_insert_reserved_download(id, argv[1], argv[2], &options) != 0)
      return 4;
#endif
    d = queue_manager_find_by_id(id);
    d->reserved_file = true;
#ifdef _WIN32
    d->file_identity = identity;
    d->has_file_identity = true;
#endif
  }
  if (!d || (d->media_kind != DOWNLOAD_MEDIA_HLS &&
             d->media_kind != DOWNLOAD_MEDIA_DASH))
    return 5;
  if (argc == 6 &&
      (strcmp(argv[5], "cancel") == 0 || strcmp(argv[5], "dash-cancel") == 0))
    atomic_store(&d->cancel_requested, true);
  if (argc == 6 &&
      (strcmp(argv[5], "pause") == 0 || strcmp(argv[5], "dash-pause") == 0))
    atomic_store(&d->pause_requested, true);
  if (argc == 6 && strcmp(argv[5], "refresh") == 0) {
    queue_manager_update_status(d->id, DOWNLOAD_ERROR);
    RequestOptions fresh = {0};
    if (queue_manager_replace_address(d->id, argv[1], &fresh, false) != IPC_RESULT_OK)
      return 7;
  }
  int rc = engine_run_download(d);
  if (rc != 0 && argc == 6 && strcmp(argv[5], "dash-refresh-after-error") == 0) {
    char url[2048];
    int length = snprintf(url, sizeof(url), "%s?token=fresh", argv[1]);
    if (length < 0 || (size_t)length >= sizeof(url))
      return 7;
    queue_manager_update_status(d->id, DOWNLOAD_ERROR);
    RequestOptions fresh = {0};
    if (queue_manager_replace_address(d->id, url, &fresh, false) != IPC_RESULT_OK)
      return 7;
    rc = engine_run_download(d);
  }
  /* Exercise restart context recovery from an intentionally paused record. */
  if (rc == 0 && argc == 6 &&
      (strcmp(argv[5], "context") == 0 || strcmp(argv[5], "dash-context") == 0))
    db_update_status(d->id, "PAUSED");
  printf("%d %llu %llu\n", rc, (unsigned long long)d->total_size,
         (unsigned long long)atomic_load(&d->bytes_downloaded));
  db_close();
  return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t **wide) {
  if (argc != 5 && argc != 6)
    return 2;
  char *argv[6] = {0};
  int result = 2;
  for (int i = 0; i < argc; i++) {
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1,
                                   NULL, 0, NULL, NULL);
    if (size <= 0 || !(argv[i] = malloc((size_t)size)) ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1,
                             argv[i], size, NULL, NULL))
      goto done;
  }
  result = run(argc, argv);
done:
  for (int i = 0; i < argc; i++)
    free(argv[i]);
  return result;
}
#else
int main(int argc, char **argv) { return run(argc, argv); }
#endif
