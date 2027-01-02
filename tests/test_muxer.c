// SPDX-License-Identifier: MIT
#include "../src/engine/muxer.h"
#include "../src/engine/hls.h"
#include "../src/engine/dash.h"

#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
  fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

static int read_packet(void *opaque, uint8_t *buffer, int size) {
  size_t n = fread(buffer, 1, (size_t)size, opaque);
  return n ? (int)n : AVERROR_EOF;
}

#if LIBAVFORMAT_VERSION_MAJOR >= 61
static int write_packet(void *opaque, const uint8_t *buffer, int size) {
#else
static int write_packet(void *opaque, uint8_t *buffer, int size) {
#endif
  return fwrite(buffer, 1, (size_t)size, opaque) == (size_t)size ? size : AVERROR(EIO);
}

static void make_source(FILE *file, const uint8_t *samples, size_t size) {
  AVFormatContext *source = NULL;
  CHECK(avformat_alloc_output_context2(&source, NULL, "matroska", NULL) == 0);
  uint8_t *buffer = av_malloc(4096);
  CHECK(buffer);
  AVIOContext *io = avio_alloc_context(buffer, 4096, 1, file, NULL, write_packet, NULL);
  CHECK(io);
  source->pb = io;
  AVStream *audio = avformat_new_stream(source, NULL);
  CHECK(audio);
  audio->time_base = (AVRational){1, 8000};
  audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
  audio->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
  audio->codecpar->sample_rate = 8000;
#if LIBAVCODEC_VERSION_MAJOR >= 59
  av_channel_layout_default(&audio->codecpar->ch_layout, 2);
#else
  audio->codecpar->channels = 2;
#endif
  audio->disposition = AV_DISPOSITION_DEFAULT;
  CHECK(av_dict_set(&audio->metadata, "language", "jpn", 0) == 0);
  CHECK(av_dict_set(&source->metadata, "comment", "Original comment", 0) == 0);
  CHECK(av_dict_set(&source->metadata, "year", "2026", 0) == 0);
  CHECK(av_dict_set(&source->metadata, "album", "Fixture album", 0) == 0);
  CHECK(av_dict_set(&source->metadata, "description", "Fixture description", 0) == 0);

  AVChapter *chapter = av_mallocz(sizeof(*chapter));
  source->chapters = av_malloc(sizeof(*source->chapters));
  CHECK(chapter && source->chapters);
  source->chapters[0] = chapter;
  source->nb_chapters = 1;
  chapter->time_base = (AVRational){1, 1000};
  chapter->start = 0;
  chapter->end = 100;
  CHECK(av_dict_set(&chapter->metadata, "title", "First chapter", 0) == 0);
  CHECK(avformat_write_header(source, NULL) == 0);

  AVPacket *packet = av_packet_alloc();
  CHECK(packet && av_new_packet(packet, (int)size) == 0);
  memcpy(packet->data, samples, size);
  packet->pts = packet->dts = 0;
  packet->flags |= AV_PKT_FLAG_KEY;
  CHECK(av_interleaved_write_frame(source, packet) == 0);
  CHECK(av_write_trailer(source) == 0);
  av_packet_free(&packet);
  avformat_free_context(source);
  av_freep(&io->buffer);
  avio_context_free(&io);
}

static void test_epoch_join(void) {
  FILE *epochs[] = {fopen(CDM_TEST_FIXTURE_DIR "/remux/audio.ts", "rb"),
                    fopen(CDM_TEST_FIXTURE_DIR "/remux/audio.ts", "rb")};
  FILE *out = tmpfile();
  CHECK(epochs[0] && epochs[1] && out);
  MuxerOptions options = {.format = MUXER_MATROSKA};
  CHECK(muxer_join_epochs(epochs, 2, out, &options) == MUXER_OK);
  rewind(out);
  AVFormatContext *ctx = avformat_alloc_context();
  uint8_t *buffer = av_malloc(4096);
  CHECK(ctx && buffer);
  AVIOContext *io = avio_alloc_context(buffer, 4096, 0, out, read_packet, NULL, NULL);
  CHECK(io);
  ctx->pb = io;
  ctx->flags |= AVFMT_FLAG_CUSTOM_IO;
  CHECK(avformat_open_input(&ctx, NULL, NULL, NULL) == 0);
  CHECK(ctx->nb_streams == 1);
  AVPacket *pkt = av_packet_alloc();
  CHECK(pkt);
  int count = 0;
  int64_t last = INT64_MIN;
  while (av_read_frame(ctx, pkt) == 0) {
    CHECK(pkt->dts > last);
    last = pkt->dts;
    ++count;
    av_packet_unref(pkt);
  }
  CHECK(count == 24);
  av_packet_free(&pkt);
  avformat_close_input(&ctx);
  av_freep(&io->buffer);
  avio_context_free(&io);
  fclose(out);
  fclose(epochs[1]);

  rewind(epochs[0]);
  epochs[1] = fopen(CDM_TEST_FIXTURE_DIR "/remux/video.webm", "rb");
  out = tmpfile();
  CHECK(epochs[1] && out);
  CHECK(muxer_join_epochs(epochs, 2, out, &options) == MUXER_UNSUPPORTED);
  fclose(out);
  fclose(epochs[0]);
  fclose(epochs[1]);
}

int main(void) {
  test_epoch_join();
  /* PCM stereo, 8 kHz, two sample frames. */
  static const unsigned char samples[] = {0x12,0x34,0x56,0x78,0x9a,0xbc,0xde,0xf0};
  static const char srt[] = "1\n00:00:01,000 --> 00:00:02,000\nSample caption\n\n";
  FILE *audio = tmpfile(), *subtitle = tmpfile(), *output = tmpfile();
  FILE *cover = tmpfile();
  CHECK(audio && subtitle && output && cover);
  static const unsigned char png[] = {
      137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,1,0,0,0,1,
      8,4,0,0,0,181,28,12,2,0,0,0,11,73,68,65,84,120,218,99,252,255,31,
      0,3,3,2,0,238,254,23,237,0,0,0,0,73,69,78,68,174,66,96,130};
  CHECK(fwrite(png, 1, sizeof(png), cover) == sizeof(png));
  rewind(cover);
  make_source(audio, samples, sizeof(samples));
  FILE *sample_audio = fopen(CDM_TEST_FIXTURE_DIR "/remux/audio.ts", "rb");
  FILE *sample_output = tmpfile();
  CHECK(sample_audio && sample_output);
  HlsSample proof = {0};
  CHECK(hls_mux_sample(sample_audio, NULL, sample_output, true, NULL, 1000, &proof));
  CHECK(strcmp(proof.audio.codec, "aac") == 0 && !proof.video.codec[0]);
  rewind(sample_audio);
  rewind(sample_output);
  CHECK(!hls_mux_sample(sample_audio, NULL, sample_output, false, NULL, 1000, &proof));
  CHECK(!proof.audio.codec[0]);
  fclose(sample_output);
  fclose(sample_audio);
  rewind(audio);
  CHECK(fwrite(srt, sizeof(srt) - 1, 1, subtitle) == 1);
  rewind(audio);
  rewind(subtitle);
  MuxerTrackMetadata captions = {.language = "fra", .title = "French"};
  MuxerInput inputs[] = {{.file = audio}, {.file = subtitle, .offset_us = 250000,
                                            .metadata = &captions}};
  FILE *sample_video = fopen(CDM_TEST_FIXTURE_DIR "/sabr/video.mp4", "rb");
  CHECK(sample_video);
  MuxerInput selected[] = {{.file = sample_video}, inputs[0], inputs[1]};
  MediaSampleRole roles[] = {SAMPLE_VIDEO, SAMPLE_AUDIO, SAMPLE_SUBTITLE};
  MediaSample verified = {0};
  sample_output = tmpfile();
  CHECK(sample_output);
  CHECK(media_mux_sample(selected, roles, 3, sample_output, MUXER_MATROSKA, NULL, 1000, &verified));
  CHECK(strcmp(verified.av.video.codec, "mpeg4") == 0 && verified.av.video.width == 16);
  CHECK(strcmp(verified.av.audio.codec, "pcm_s16le") == 0);
  CHECK(strcmp(verified.subtitle.codec, "subrip") == 0);
  CHECK(verified.subtitle.first_dts_us == 1250000);
  rewind(sample_output);
  AVFormatContext *checked = avformat_alloc_context();
  uint8_t *checked_buffer = av_malloc(4096);
  CHECK(checked && checked_buffer);
  AVIOContext *checked_io = avio_alloc_context(checked_buffer, 4096, 0,
                                              sample_output, read_packet, NULL, NULL);
  CHECK(checked_io);
  checked->pb = checked_io;
  checked->flags |= AVFMT_FLAG_CUSTOM_IO;
  CHECK(avformat_open_input(&checked, NULL, av_find_input_format("matroska"), NULL) == 0);
  CHECK(checked->nb_streams == 3);
  CHECK(checked->streams[0]->codecpar->codec_id == AV_CODEC_ID_MPEG4);
  CHECK(checked->streams[1]->codecpar->codec_id == AV_CODEC_ID_PCM_S16LE);
  CHECK(checked->streams[2]->codecpar->codec_id == AV_CODEC_ID_SUBRIP);
  const AVDictionaryEntry *language = av_dict_get(checked->streams[2]->metadata, "language", NULL, 0);
  CHECK(language && strcmp(language->value, "fra") == 0);
  avformat_close_input(&checked);
  av_freep(&checked_io->buffer);
  avio_context_free(&checked_io);
  fclose(sample_output);
  fclose(sample_video);
  rewind(audio);
  rewind(subtitle);
  MuxerOptions options = {.format = MUXER_MATROSKA,
                          .title = "Test recording", .artist = "Test author", .cover = cover};
  CHECK(muxer_copy(inputs, 2, output, &options) == MUXER_OK);
  rewind(output);
  AVFormatContext *media = avformat_alloc_context();
  unsigned char *buffer = av_malloc(4096);
  CHECK(media && buffer);
  AVIOContext *io = avio_alloc_context(buffer, 4096, 0, output, read_packet, NULL, NULL);
  CHECK(io);
  media->pb = io;
  media->flags |= AVFMT_FLAG_CUSTOM_IO;
  CHECK(avformat_open_input(&media, NULL, av_find_input_format("matroska"), NULL) == 0);
  CHECK(media->nb_streams == 3);
  const AVStream *art = media->streams[2];
  CHECK(art->disposition & AV_DISPOSITION_ATTACHED_PIC);
  CHECK(art->attached_pic.size == sizeof(png));
  CHECK(memcmp(art->attached_pic.data, png, sizeof(png)) == 0);
  AVDictionaryEntry *tag = av_dict_get(media->metadata, "title", NULL, 0);
  CHECK(tag && strcmp(tag->value, "Test recording") == 0);
  tag = av_dict_get(media->metadata, "artist", NULL, 0);
  CHECK(tag && strcmp(tag->value, "Test author") == 0);
  tag = av_dict_get(media->metadata, "comment", NULL, 0);
  CHECK(tag && strcmp(tag->value, "Original comment") == 0);
  tag = av_dict_get(media->metadata, "date", NULL, 0);
  CHECK(tag && strcmp(tag->value, "2026") == 0);
  tag = av_dict_get(media->metadata, "album", NULL, 0);
  CHECK(tag && strcmp(tag->value, "Fixture album") == 0);
  tag = av_dict_get(media->metadata, "description", NULL, 0);
  CHECK(tag && strcmp(tag->value, "Fixture description") == 0);
  tag = av_dict_get(media->streams[0]->metadata, "language", NULL, 0);
  CHECK(tag && strcmp(tag->value, "jpn") == 0);
  CHECK(media->streams[0]->disposition & AV_DISPOSITION_DEFAULT);
  CHECK(media->nb_chapters == 1);
  tag = av_dict_get(media->chapters[0]->metadata, "title", NULL, 0);
  CHECK(tag && strcmp(tag->value, "First chapter") == 0);
  CHECK(av_rescale_q(media->chapters[0]->end, media->chapters[0]->time_base,
                     (AVRational){1, 1000}) == 100);
  CHECK(media->streams[0]->codecpar->codec_id == AV_CODEC_ID_PCM_S16LE);
  CHECK(media->streams[0]->codecpar->sample_rate == 8000);
  CHECK(media->streams[1]->codecpar->codec_id == AV_CODEC_ID_SUBRIP);
  AVPacket *packet = av_packet_alloc();
  CHECK(packet);
  CHECK(av_read_frame(media, packet) == 0);
  if (packet->stream_index == 2) {
    av_packet_unref(packet);
    CHECK(av_read_frame(media, packet) == 0);
  }
  CHECK(packet->stream_index == 0);
  CHECK(packet->size == 8 && memcmp(packet->data, samples, sizeof(samples)) == 0);
  av_packet_unref(packet);
  CHECK(av_read_frame(media, packet) == 0 && packet->stream_index == 1);
  CHECK(packet->size == 14 && memcmp(packet->data, "Sample caption", 14) == 0);
  AVRational tb = media->streams[1]->time_base;
  CHECK(av_rescale_q(packet->pts, tb, (AVRational){1, 1000}) == 1250);
  av_packet_free(&packet);
  avformat_close_input(&media);
  av_freep(&io->buffer);
  avio_context_free(&io);
  fclose(cover);
  fclose(output);
  fclose(subtitle);
  fclose(audio);
  return 0;
}
