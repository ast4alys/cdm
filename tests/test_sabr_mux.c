// SPDX-License-Identifier: MIT
#include "../src/engine/muxer.h"
#include "../src/engine/youtube_transfer.h"
#include "../src/platform/file_io.h"
#include "../src/platform/ipc_protocol.h"
#include "../src/platform/paths.h"
#include "../src/utils/path.h"

#include <libavformat/avformat.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
  fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

static size_t part(unsigned char *out, unsigned char type,
                   const unsigned char *input, size_t size) {
  CHECK(size < 16384);
  out[0] = type;
  size_t n = 2;
  if (size < 128)
    out[1] = (unsigned char)size;
  else {
    out[1] = (unsigned char)(128 | (size & 63));
    out[n++] = (unsigned char)(size >> 6);
  }
  memcpy(out + n, input, size);
  return n + size;
}

static size_t frame(unsigned char *out, const unsigned char *bytes, size_t size,
                    unsigned char id, unsigned char itag, bool init) {
  unsigned char header[] = {8,id,18,11,'f','i','x','t','u','r','e','1','2','3','4',
      24,itag,1,64,init,72,1,122,8,8,0,16,232,7,24,232,7};
  unsigned char body[4096];
  CHECK(size < sizeof(body) - 1);
  body[0] = id;
  memcpy(body + 1, bytes, size);
  size_t n = part(out, 20, header, sizeof(header));
  n += part(out + n, 21, body, size + 1);
  return n + part(out + n, 22, body, 1);
}

static size_t make_track(unsigned char *out, const char *path, unsigned char id,
                         unsigned char itag) {
  FILE *file = fopen(path, "rb");
  CHECK(file);
  unsigned char bytes[4096];
  size_t size = fread(bytes, 1, sizeof(bytes), file);
  CHECK(feof(file) && size > 8);
  fclose(file);
  for (size_t i = 4; i + 4 < size; ++i) {
    if (memcmp(bytes + i, "moof", 4) == 0) {
      const size_t init = i - 4;
      const size_t written = frame(out, bytes, init, id, itag, true);
      return written + frame(out + written, bytes + init, size - init, id, itag, false);
    }
  }
  CHECK(false);
  return 0;
}

static AVFormatContext *open_media(const char *path) {
  AVFormatContext *result = NULL;
  CHECK(avformat_open_input(&result, path, NULL, NULL) == 0);
  CHECK(avformat_find_stream_info(result, NULL) >= 0);
  return result;
}

static void check_cover(const char *input, const char *path, MuxerFormat format,
                        bool expect_picture) {
  FILE *source = fopen(input, "rb"), *cover = fopen("cover.png", "rb");
  FILE *dest = fopen(path, "w+b");
  CHECK(source && cover && dest);
  MuxerInput track = {.file = source};
  MuxerOptions options = {.format = format, .cover = cover,
      .title = "Cover fixture", .artist = "Cover artist"};
  CHECK(muxer_copy(&track, 1, dest, &options) == MUXER_OK);
  fclose(source);
  CHECK(fclose(dest) == 0);
  AVFormatContext *media = open_media(path);
  const AVDictionaryEntry *title = av_dict_get(media->metadata, "title", NULL, 0);
  CHECK(title && strcmp(title->value, options.title) == 0);
  CHECK(media->nb_streams == (expect_picture ? 2 : 1));
  if (expect_picture) {
    uint8_t expected[256];
    CHECK(fseek(cover, 0, SEEK_SET) == 0);
    size_t size = fread(expected, 1, sizeof(expected), cover);
    const AVStream *art = media->streams[1];
    CHECK(art->disposition & AV_DISPOSITION_ATTACHED_PIC);
    CHECK(art->attached_pic.size == (int)size);
    CHECK(memcmp(art->attached_pic.data, expected, size) == 0);
  }
  fclose(cover);
  avformat_close_input(&media);
}

int main(void) {
  check_cover("audio.m4a", "cover.mp4", MUXER_MP4, true);
  check_cover("audio.m4a", "cover.m4a", MUXER_M4A, true);
  check_cover("audio.webm", "cover.webm", MUXER_WEBM, false);
  unsigned char ump[8192];
  size_t size = make_track(ump, "video.mp4", 3, 160);
  size += make_track(ump + size, "audio.m4a", 4, 140);
  char root[IPC_MAX_PATH_LEN] = ".";
#ifdef _WIN32
  CHECK(cdm_path_windows_download_root(root, sizeof(root)));
#endif
  char video_path[IPC_MAX_PATH_LEN], audio_path[IPC_MAX_PATH_LEN];
  CHECK(path_join(root, "video.part", video_path, sizeof(video_path)));
  CHECK(path_join(root, "audio.part", audio_path, sizeof(audio_path)));
  CHECK(file_preallocate(video_path, 0) == 0);
  CHECK(file_preallocate(audio_path, 0) == 0);
  YoutubeTrackState video = {.file = file_open_rw(video_path), .itag = 160};
  YoutubeTrackState audio = {.file = file_open_rw(audio_path), .itag = 140};
  CHECK(video.file != INVALID_FILE_HANDLE && audio.file != INVALID_FILE_HANDLE);
  CHECK(youtube_process_ump(ump, size, "fixture1234", &video, &audio));
  CHECK(video.initialized && video.has_segment && video.last_segment == 1);
  CHECK(audio.initialized && audio.has_segment && audio.last_segment == 1);
  file_close(video.file);
  file_close(audio.file);
  FILE *v = file_fopen(video_path, "rb"), *a = file_fopen(audio_path, "rb");
  FILE *captions = fopen("captions.vtt", "rb"), *out = fopen("result.mkv", "w+b");
  CHECK(v && a && captions && out);
  MuxerInput inputs[] = {{.file = v}, {.file = a},
                         {.file = captions, .language = "eng"}};
  MuxerOptions options = {.format = MUXER_MATROSKA, .title = "Offline SABR fixture",
                          .artist = "Fixture uploader"};
  CHECK(muxer_copy(inputs, 3, out, &options) == MUXER_OK);
  CHECK(fclose(out) == 0);
  fclose(v);
  fclose(a);
  fclose(captions);
  AVFormatContext *sources[] = {open_media("video.mp4"), open_media("audio.m4a")};
  AVFormatContext *result = open_media("result.mkv");
  CHECK(result->nb_streams == 3);
  const AVDictionaryEntry *title = av_dict_get(result->metadata, "title", NULL, 0);
  CHECK(title && strcmp(title->value, options.title) == 0);
  const AVDictionaryEntry *artist = av_dict_get(result->metadata, "artist", NULL, 0);
  CHECK(artist && strcmp(artist->value, options.artist) == 0);
  CHECK(result->streams[2]->codecpar->codec_id == AV_CODEC_ID_WEBVTT);
  unsigned count[] = {0, 0, 0};
  AVPacket *expected = av_packet_alloc(), *actual = av_packet_alloc();
  CHECK(expected && actual);
  int64_t last[] = {INT64_MIN, INT64_MIN};
  while (av_read_frame(result, actual) >= 0) {
    int i = actual->stream_index;
    CHECK(i >= 0 && i <= 2);
    ++count[i];
    if (i < 2) {
      const AVCodecParameters *from = sources[i]->streams[0]->codecpar;
      const AVCodecParameters *to = result->streams[i]->codecpar;
      CHECK(from->codec_id == to->codec_id && from->width == to->width &&
            from->height == to->height && from->sample_rate == to->sample_rate);
      CHECK(av_read_frame(sources[i], expected) == 0);
      CHECK(expected->size == actual->size &&
            memcmp(expected->data, actual->data, actual->size) == 0);
      CHECK(actual->dts >= last[i]);
      last[i] = actual->dts;
      av_packet_unref(expected);
    }
    av_packet_unref(actual);
  }
  CHECK(count[0] == 4 && count[1] > 0 && count[2] == 1);
  CHECK(av_read_frame(sources[0], expected) == AVERROR_EOF);
  CHECK(av_read_frame(sources[1], expected) == AVERROR_EOF);
  av_packet_free(&actual);
  av_packet_free(&expected);
  avformat_close_input(&result);
  avformat_close_input(&sources[0]);
  avformat_close_input(&sources[1]);
  return 0;
}
