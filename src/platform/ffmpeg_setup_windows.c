// SPDX-License-Identifier: MIT
#include "ffmpeg_setup_windows.h"

#include "curl_client.h"
#include "file_io.h"
#include "file_io_windows.h"
#include "paths.h"
#include "sha256.h"
#include "../utils/log.h"

#include <windows.h>
#include <bcrypt.h>
#include <stdlib.h>
#include <string.h>

#define FFMPEG_VERSION "9.1"
#define FFMPEG_BUILD "ffmpeg-" FFMPEG_VERSION "-essentials_build"
static const char archive_url[] = "https://github.com/GyanD/codexffmpeg/releases/download/"
                                  FFMPEG_VERSION "/" FFMPEG_BUILD ".7z";
static const char archive_digest[] = "835b9a733445ba7a56a37a26cf7bde84e2f3ce7da2a8ec984276bb2abb1b922c";
static const char executable_digest[] = "ed8f66cb877087a96f5bbb40a2944f0e764f2ad8870d5cb647360d912e62bc07";
static const size_t archive_size = 36671021;
static const size_t executable_size = 110590976;

int ffmpeg_setup_prompt(void) {
  return MessageBoxW(NULL,
      L"Install FFmpeg to combine this download's video and audio into one MP4?\n\n"
      L"CDM will download about 35 MB and install it for your Windows account. "
      L"Choose No to keep separate tracks in future downloads, or Cancel to skip setup this time.",
      L"CDM media downloads", MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2 |
      MB_SETFOREGROUND | MB_TOPMOST);
}

int ffmpeg_setup_consent(void) {
  char path[1024];
  cdm_path_state_file("ffmpeg-consent", path, sizeof(path));
  char *text = file_read_bounded(path, 3);
  int choice = 0;
  if (text && strcmp(text, "yes") == 0)
    choice = IDYES;
  else if (text && strcmp(text, "no") == 0)
    choice = IDNO;
  free(text);
  return choice;
}

bool ffmpeg_setup_save_consent(int choice) {
  if ((choice != IDYES && choice != IDNO) || cdm_path_ensure(CDM_PATH_STATE) != 0)
    return false;
  char path[1024];
  cdm_path_state_file("ffmpeg-consent", path, sizeof(path));
  const char *text = choice == IDYES ? "yes" : "no";
  return path[0] && file_write_replace(path, text, strlen(text));
}

static bool cache_path(char *path, size_t size) {
  char dir[1024];
  cdm_path_dir(CDM_PATH_CACHE, dir, sizeof(dir));
  if (!dir[0])
    return false;
  int n = snprintf(path, size, "%s\\ffmpeg-" FFMPEG_VERSION "-cdm.exe", dir);
  return n > 0 && (size_t)n < size;
}

static bool matches(const char *path, size_t expected_size, const char *expected_sha256) {
  if (file_get_size(path) != expected_size)
    return false;
  FILE *file = file_fopen(path, "rb");
  if (!file)
    return false;
  SHA256_CTX sha;
  sha256_init(&sha);
  unsigned char buffer[16384];
  size_t remaining = expected_size;
  while (remaining) {
    size_t read = fread(buffer, 1, remaining < sizeof(buffer) ? remaining : sizeof(buffer), file);
    if (!read)
      break;
    remaining -= read;
    sha256_update(&sha, buffer, read);
  }
  bool complete = !remaining && fgetc(file) == EOF && !ferror(file);
  fclose(file);
  unsigned char hash[SHA256_BLOCK_SIZE];
  char digest[65];
  sha256_final(&sha, hash);
  sha256_to_hex(hash, digest);
  return complete && strcmp(digest, expected_sha256) == 0;
}

bool ffmpeg_setup_find_cached(char *path, size_t size) {
  return cache_path(path, size) && matches(path, executable_size, executable_digest);
}

typedef struct {
  FILE *file;
  size_t written;
  const _Atomic bool *cancel;
  const _Atomic bool *pause;
} ArchiveDownload;

static size_t write_archive(char *bytes, size_t size, size_t count, void *userdata) {
  ArchiveDownload *download = userdata;
  if (size == 0 || count > (archive_size - download->written) / size)
    return 0;
  size_t written = fwrite(bytes, size, count, download->file);
  download->written += size * written;
  return size * written;
}

static bool fetch_archive(FILE *file, void *userdata) {
  ArchiveDownload *download = userdata;
  CURL *curl = curl_easy_init();
  if (!curl)
    return false;
  DownloadManagerConfig config;
  config_get(&config);
  download->file = file;
  curl_easy_setopt(curl, CURLOPT_URL, archive_url);
  bool https_only = curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https") == CURLE_OK &&
      curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https") == CURLE_OK;
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 4L);
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
  curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)archive_size);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "cdm-ffmpeg-setup/1");
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_archive);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, download);
  bool ok = https_only && curl_apply_proxy(curl, &config) == CURLE_OK &&
      curl_perform_interruptible(curl, download->cancel, download->pause) == CURLE_OK &&
      download->written == archive_size;
  curl_easy_cleanup(curl);
  return ok;
}

static bool extract_executable(const char *archive, const char *dir,
                               const _Atomic bool *cancel, const _Atomic bool *pause) {
  wchar_t system[MAX_PATH];
  UINT length = GetSystemDirectoryW(system, _countof(system));
  char tar[MAX_PATH * 3 + sizeof("\\tar.exe")];
  if (!length || length >= _countof(system) ||
      !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, system, -1,
                          tar, sizeof(tar) - sizeof("\\tar.exe"), NULL, NULL))
    return false;
  strcat(tar, "\\tar.exe");
  const char *args[] = {tar, "-xf", archive, "-C", dir, "--strip-components", "2",
                        FFMPEG_BUILD "/bin/ffmpeg.exe", NULL};
  return spawn_windows_process(args, cancel, pause, 120) == 0;
}

bool ffmpeg_setup_install(const _Atomic bool *cancel, const _Atomic bool *pause) {
  char target[1024], staging[1100], archive[1200], extracted[1200];
  unsigned long long nonce;
  if (!cache_path(target, sizeof(target)) || cdm_path_ensure(CDM_PATH_CACHE) != 0 ||
      BCryptGenRandom(NULL, (PUCHAR)&nonce, sizeof(nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    return false;
  snprintf(staging, sizeof(staging), "%s-%016llx", target, nonce);
  snprintf(archive, sizeof(archive), "%s\\ffmpeg.7z", staging);
  snprintf(extracted, sizeof(extracted), "%s\\ffmpeg.exe", staging);
  wchar_t *wide_staging = file_wide_path(staging);
  if (!wide_staging || !CreateDirectoryW(wide_staging, NULL)) {
    free(wide_staging);
    return false;
  }

  ArchiveDownload download = {.cancel = cancel, .pause = pause};
  LOG_INFO("Downloading FFmpeg " FFMPEG_VERSION " for media merging");
  bool ok = file_write_replace_stream(archive, fetch_archive, &download) &&
      matches(archive, archive_size, archive_digest) &&
      extract_executable(archive, staging, cancel, pause) &&
      matches(extracted, executable_size, executable_digest);
  if (ok) {
    wchar_t *source = file_wide_path(extracted);
    wchar_t *destination = file_wide_path(target);
    ok = source && destination && !(cancel && atomic_load(cancel)) &&
         !(pause && atomic_load(pause)) &&
         MoveFileExW(source, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    free(source);
    free(destination);
  }
  if (ok)
    LOG_INFO("Installed FFmpeg " FFMPEG_VERSION " for media merging");
  else
    LOG_WARN("FFmpeg setup did not complete");
  file_remove(extracted);
  file_remove(archive);
  RemoveDirectoryW(wide_staging);
  free(wide_staging);
  return ok;
}
