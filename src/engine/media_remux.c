// SPDX-License-Identifier: MIT
#include "media_remux.h"
#include "dash.h"
#include "muxer.h"
#include "../platform/file_io.h"
#include <openssl/evp.h>
#include <string.h>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

bool media_write_stream(FILE *input, FileHandle output, uint64_t *offset,
                        const Download *download) {
  unsigned char buffer[32768];
  while (!atomic_load(&download->cancel_requested) && !atomic_load(&download->pause_requested)) {
    size_t n = fread(buffer, 1, sizeof(buffer), input);
    if (!n)
      return feof(input) && !ferror(input);
    if (*offset > (uint64_t)INT64_MAX - n || file_pwrite(output, buffer, n, *offset) != 0)
      return false;
    *offset += n;
  }
  return false;
}

static FILE *staged_file(const char *path, bool write) {
#ifdef _WIN32
  /* The caller holds identity-checked stage guards over these paths. */
  return file_fopen(path, write ? "r+b" : "rb");
#else
  int fd = open(path, (write ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return NULL;
  struct stat info;
  FILE *file = NULL;
  if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == geteuid() &&
      (!write || (info.st_size == 0 && info.st_nlink == 1)))
    file = fdopen(fd, write ? "r+b" : "rb");
  if (!file)
    close(fd);
  return file;
#endif
}

static FILE *decode_cover(const RequestOptions *request) {
  if (!request || !request->media_cover_base64[0])
    return NULL;
  const char *text = request->media_cover_base64;
  size_t length = strlen(text);
  if (length % 4 || length < 4)
    return NULL;
  unsigned char data[3 * IPC_MEDIA_COVER_BASE64_MAX / 4];
  int size = EVP_DecodeBlock(data, (const unsigned char *)text, (int)length);
  if (size < 0)
    return NULL;
  size -= (text[length - 1] == '=') + (text[length - 2] == '=');
  if (size < 8 || size > 8192 ||
      (memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0 &&
       !(data[0] == 255 && data[1] == 216 && data[2] == 255)))
    return NULL;
  FILE *cover = file_open_scratch(NULL);
  if (!cover)
    return NULL;
  if (fwrite(data, 1, (size_t)size, cover) != (size_t)size ||
      fseek(cover, 0, SEEK_SET) != 0) {
    fclose(cover);
    return NULL;
  }
  return cover;
}

int media_remux_native(const char *input, const char *audio, const char *subtitle,
                       const char *language, const char *output,
                       MuxerFormat format, const Download *download, int timeout,
                       const MuxerTrackMetadata *renditions) {
  MuxerInput inputs[3] = {{.file = staged_file(input, false)}};
  size_t count = 1;
  if (audio)
    inputs[count++] = (MuxerInput){.file = staged_file(audio, false), .metadata = renditions};
  if (subtitle)
    inputs[count++] = (MuxerInput){.file = staged_file(subtitle, false), .language = language,
        .metadata = renditions ? &renditions[1] : NULL,
        .offset_us = renditions ? renditions[1].offset_us : 0};
  FILE *out = staged_file(output, true);
  const RequestOptions *request = download->request;
  MuxerOptions options = {
      .format = format,
      .cover = decode_cover(request),
      .title = request && request->media_title[0] ? request->media_title : NULL,
      .artist = request && request->media_author[0] ? request->media_author : NULL,
      .cancel = &download->cancel_requested,
      .pause = &download->pause_requested,
      .timeout_sec = timeout,
  };
  MuxerResult result = MUXER_IO_ERROR;
  if (out) {
    if (download->strict_stream) {
      MediaSampleRole roles[3] = {download->media_kind == DOWNLOAD_MEDIA_DASH ||
          audio || !download->site_format_has_audio ? SAMPLE_VIDEO : SAMPLE_AV};
      if (audio)
        roles[1] = SAMPLE_AUDIO;
      if (subtitle)
        roles[count - 1] = SAMPLE_SUBTITLE;
      result = media_mux_verified(inputs, roles, count, out, &options,
                                  download->site_format_has_audio);
    } else {
      result = muxer_copy(inputs, count, out, &options);
    }
  }
  if (options.cover)
    fclose(options.cover);
  if (out && fclose(out) != 0 && result == MUXER_OK)
    result = MUXER_IO_ERROR;
  for (size_t i = 0; i < count; ++i)
    if (inputs[i].file)
      fclose(inputs[i].file);
  return result == MUXER_OK ? 0 : result == MUXER_INTERRUPTED ? -2 : -1;
}
