// SPDX-License-Identifier: MIT
#include "../src/engine/youtube_transfer.h"
#include "../src/engine/engine_runner.h"
#include "../src/engine/youtube_sabr.h"
#include "../src/core/queue_manager.h"
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define CHECK(expr) do { if (!(expr)) { \
  fprintf(stderr, "line %d: %s (Win32 %lu)\n", __LINE__, #expr, GetLastError()); \
  goto cleanup; \
} } while (0)

static void part(unsigned char *out, size_t *length, unsigned char type,
                 const unsigned char *body, size_t size) {
  out[(*length)++] = type;
  out[(*length)++] = (unsigned char)size;
  memcpy(out + *length, body, size);
  *length += size;
}

static void segment(unsigned char *out, size_t *length, unsigned char id,
                    unsigned char itag, unsigned char number, const char *bytes,
                    bool end) {
  const unsigned char header[] = {8,id,18,11,'f','i','x','t','u','r','e','1','2','3','4',
      24,itag,1,72,number,112,3,122,8,8,0,16,232,7,24,232,7};
  unsigned char payload[] = {id, bytes[0], bytes[1], bytes[2]};
  part(out, length, 20, header, sizeof(header));
  part(out, length, 21, payload, sizeof(payload));
  if (end)
    part(out, length, 22, &id, 1);
}

static bool matches(const char *path, const FileIdentity *identity,
                    uint64_t offset, const char *expected) {
  uint64_t size;
  FILE *file = file_download_read_owned(path, identity, &size);
  if (!file)
    return false;
  char tail[16];
  size_t n = strlen(expected);
  bool ok = size == offset + n && _fseeki64(file, (int64_t)offset, SEEK_SET) == 0 &&
            fread(tail, 1, n, file) == n && memcmp(tail, expected, n) == 0;
  fclose(file);
  return ok;
}

int main(void) {
  wchar_t directory[MAX_PATH], temp[MAX_PATH];
  if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"ytf", 0, directory) ||
      !DeleteFileW(directory) || !CreateDirectoryW(directory, NULL))
    return 1;
  char root[1024];
  char video_path[1024], audio_path[1024];
  FileIdentity vi, ai;
  bool have_video = false, have_audio = false;
  FileHandle vf = INVALID_FILE_HANDLE, af = INVALID_FILE_HANDLE;
  YoutubeResponseFile response = {0};
  int result = 1;
  CHECK(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, directory, -1,
                            root, sizeof(root), NULL, NULL) && _putenv_s("DOWNLOADMGR_ROOT", root) == 0);
  Download legacy = {.site_grab = true, .media_kind = DOWNLOAD_MEDIA_VIDEO,
                     .site_format_id = "401"};
  CHECK(engine_run_download(&legacy) == -8);
  unsigned char capture[54] = {0x2a, 3, 1, 2, 3, 0x8a, 1, 3, 8, 0x91, 3,
      0x82, 1, 3, 8, 0x8c, 1, 0x9a, 1, 34, 0x12, 32};
  memset(capture + 22, 0x5a, 32);
  SabrCapturedRequest captured = {0};
  CHECK(sabr_parse_captured_request(capture, sizeof(capture), 401, &captured) &&
        captured.video_format_length == 3 && captured.audio_itag == 140);
  snprintf(video_path, sizeof(video_path), "%s\\video", root);
  snprintf(audio_path, sizeof(audio_path), "%s\\audio", root);
  const uint64_t offset = (1ULL << 32) + 17;
  CHECK(file_download_reserve(video_path, offset, &vi) == 0);
  have_video = true;
  CHECK(file_download_reserve(audio_path, offset, &ai) == 0);
  have_audio = true;
  vf = file_download_open_owned(video_path, &vi);
  af = file_download_open_owned(audio_path, &ai);
  CHECK(vf != INVALID_FILE_HANDLE && af != INVALID_FILE_HANDLE);
  YoutubeTrackState video = {.file = vf, .itag = 160};
  YoutubeTrackState audio = {.file = af, .itag = 140};
  unsigned char ump[256];
  size_t len = 0;
  segment(ump, &len, 3, 160, 1, "vid", false);
  segment(ump, &len, 4, 140, 1, "aud", true);
  const unsigned char video_id = 3;
  part(ump, &len, 22, &video_id, 1);
  segment(ump, &len, 3, 160, 2, "eo!", true);
  segment(ump, &len, 4, 140, 2, "io!", true);
  CHECK(youtube_response_open(&response, video_path));
  DWORD flags;
  CHECK(GetHandleInformation((HANDLE)_get_osfhandle(_fileno(response.file)), &flags) &&
        !(flags & HANDLE_FLAG_INHERIT));
  CHECK(youtube_response_append(&response, ump, 1));
  CHECK(youtube_response_append(&response, ump + 1, len - 1));
  CHECK(response.media_bytes == 12 && youtube_response_map(&response));
  CHECK(youtube_process_ump(response.data, response.length, "fixture1234", &video, &audio));
  youtube_response_close(&response);
  CHECK(video.last_segment == 2 && audio.last_segment == 2 &&
        video.bytes == 6 && audio.bytes == 6);
  YoutubeTrackState saved_v, saved_a;
  memcpy(&saved_v, &video, sizeof(video));
  memcpy(&saved_a, &audio, sizeof(audio));
  len = 0;
  segment(ump, &len, 3, 160, 3, "BAD", true);
  segment(ump, &len, 4, 140, 3, "bad", false);
  for (unsigned i = 0; i < 2; ++i) {
    CHECK(youtube_response_open(&response, video_path));
    CHECK(youtube_response_append(&response, ump, len));
    CHECK(youtube_response_map(&response));
    CHECK(!youtube_process_ump(response.data, response.length, "fixture1234", &video, &audio));
    youtube_response_close(&response);
    CHECK(memcmp(&video, &saved_v, sizeof(video)) == 0 &&
          memcmp(&audio, &saved_a, sizeof(audio)) == 0);
    uint64_t video_size, audio_size;
    CHECK(file_handle_size(vf, &video_size) && video_size == offset + 6 &&
          file_handle_size(af, &audio_size) && audio_size == offset + 6);
    if (i == 0) {
      const unsigned char audio_id = 4;
      part(ump, &len, 22, &audio_id, 1);
      ump[len++] = 21; // malformed frame after both track states advance
    }
  }
  len = 0;
  segment(ump, &len, 3, 160, 3, "BAD", false);
  segment(ump, &len, 4, 140, 3, "bad", true);
  segment(ump, &len, 5, 160, 3, "BAD", true);
  const char *error;
  CHECK(!youtube_process_ump_ex(ump, len, "fixture1234", &video, &audio, &error) &&
        strcmp(error, "YouTube returned overlapping segments for one track") == 0);
  CHECK(memcmp(&video, &saved_v, sizeof(video)) == 0 &&
        memcmp(&audio, &saved_a, sizeof(audio)) == 0);
  file_close(vf);
  file_close(af);
  vf = af = INVALID_FILE_HANDLE;
  CHECK(matches(video_path, &vi, offset, "video!"));
  CHECK(matches(audio_path, &ai, offset, "audio!"));
  CHECK(youtube_response_open(&response, video_path));
  CHECK(!youtube_response_append(&response, ump, (1ULL << 30) + 1));
  youtube_response_close(&response);
  CHECK(youtube_response_open(&response, video_path));
  CHECK(!youtube_response_map(&response));
  youtube_response_close(&response);
  CHECK(youtube_response_open(&response, NULL));
  CHECK(youtube_response_append(&response, ump, len));
  CHECK(youtube_response_map(&response));
  youtube_response_close(&response);
  result = 0;
cleanup:
  youtube_response_close(&response);
  file_close(vf);
  file_close(af);
  if (have_video && file_download_remove_owned(video_path, &vi) != 0)
    result = 1;
  if (have_audio && file_download_remove_owned(audio_path, &ai) != 0)
    result = 1;
  if (!RemoveDirectoryW(directory))
    result = 1;
  return result;
}
