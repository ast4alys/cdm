// SPDX-License-Identifier: MIT
#include "muxer.h"
#include "dash.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/time.h>

#ifdef _WIN32
#define mux_seek _fseeki64
#define mux_tell _ftelli64
#else
#define mux_seek fseeko
#define mux_tell ftello
#endif

#define MAX_INPUTS 64
#define MAX_STREAMS 128
#define MAX_CHAPTERS 4096

typedef struct {
  AVFormatContext *media;
  AVIOContext *io;
  AVPacket *packet;
  int stream_map[MAX_STREAMS];
  int64_t offset_us;
} Source;

typedef struct {
  const MuxerOptions *options;
  int64_t deadline;
  bool source_cover;
  MediaSample *sample;
  bool saw_video_packet, saw_audio_packet, saw_subtitle_packet;
} MuxerControl;

static int interrupted(void *opaque) {
  const MuxerControl *control = opaque;
  const MuxerOptions *options = control->options;
  return (options->cancel && atomic_load(options->cancel)) ||
         (options->pause && atomic_load(options->pause)) ||
         (control->deadline && av_gettime_relative() >= control->deadline);
}

static int read_bytes(void *opaque, uint8_t *buffer, int size) {
  FILE *file = opaque;
  size_t n = fread(buffer, 1, (size_t)size, file);
  return n ? (int)n : ferror(file) ? AVERROR(EIO) : AVERROR_EOF;
}

#if LIBAVFORMAT_VERSION_MAJOR >= 61
static int write_bytes(void *opaque, const uint8_t *buffer, int size) {
#else
static int write_bytes(void *opaque, uint8_t *buffer, int size) {
#endif
  return fwrite(buffer, 1, (size_t)size, opaque) == (size_t)size
             ? size : AVERROR(EIO);
}

static int64_t seek_bytes(void *opaque, int64_t offset, int whence) {
  FILE *file = opaque;
  whence &= ~AVSEEK_FORCE;
  if (whence == AVSEEK_SIZE) {
    int64_t position = mux_tell(file);
    if (position < 0 || mux_seek(file, 0, SEEK_END) != 0)
      return AVERROR(EIO);
    int64_t length = mux_tell(file);
    return mux_seek(file, position, SEEK_SET) == 0 && length >= 0
               ? length : AVERROR(EIO);
  }
  if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
    return AVERROR(EINVAL);
  if (mux_seek(file, offset, whence) != 0)
    return AVERROR(EIO);
  int64_t position = mux_tell(file);
  return position >= 0 ? position : AVERROR(EIO);
}

static AVIOContext *file_io(FILE *file, bool writing) {
  const int size = 32768;
  uint8_t *buffer = av_malloc(size);
  if (!buffer)
    return NULL;
  AVIOContext *io = avio_alloc_context(buffer, size, writing, file,
      writing ? NULL : read_bytes, writing ? write_bytes : NULL, seek_bytes);
  if (!io)
    av_free(buffer);
  return io;
}

static void free_io(AVIOContext **io) {
  if (*io)
    av_freep(&(*io)->buffer);
  avio_context_free(io);
}

static int deny_open(AVFormatContext *media, AVIOContext **io, const char *url,
                     int flags, AVDictionary **options) {
  (void)media;
  (void)io;
  (void)url;
  (void)flags;
  (void)options;
  return AVERROR(EACCES);
}

static bool shift_time(int64_t *timestamp, int64_t offset) {
  if (*timestamp == AV_NOPTS_VALUE)
    return true;
  if ((offset > 0 && *timestamp > INT64_MAX - offset) ||
      (offset < 0 && *timestamp <= INT64_MIN - offset))
    return false;
  *timestamp += offset;
  return true;
}

static int copy_chapters(AVFormatContext *output, const Source *source) {
  const AVFormatContext *input = source->media;
  if (input->nb_chapters > MAX_CHAPTERS - output->nb_chapters)
    return AVERROR_INVALIDDATA;
  if (input->nb_chapters == 0)
    return 0;
  AVChapter **chapters = av_realloc_array(output->chapters,
      output->nb_chapters + input->nb_chapters, sizeof(*chapters));
  if (!chapters)
    return AVERROR(ENOMEM);
  output->chapters = chapters;
  for (unsigned i = 0; i < input->nb_chapters; ++i) {
    const AVChapter *from = input->chapters[i];
    AVChapter *to = av_mallocz(sizeof(*to));
    if (!to)
      return AVERROR(ENOMEM);
    to->id = output->nb_chapters;
    output->chapters[output->nb_chapters++] = to;
    to->time_base = from->time_base;
    to->start = from->start;
    to->end = from->end;
    int64_t offset = av_rescale_q(source->offset_us, AV_TIME_BASE_Q, to->time_base);
    if (!shift_time(&to->start, offset) || !shift_time(&to->end, offset))
      return AVERROR_INVALIDDATA;
    int rc = av_dict_copy(&to->metadata, from->metadata, 0);
    if (rc < 0)
      return rc;
  }
  return 0;
}

static bool picture_dimensions(const uint8_t *data, size_t size, bool png,
                               int *width, int *height) {
  if (png) {
    if (size < 24 || AV_RB32(data + 8) != 13 || memcmp(data + 12, "IHDR", 4))
      return false;
    uint32_t w = AV_RB32(data + 16), h = AV_RB32(data + 20);
    if (!w || !h || w > UINT16_MAX || h > UINT16_MAX)
      return false;
    *width = (int)w;
    *height = (int)h;
    return true;
  }
  for (size_t i = 2; i + 4 <= size;) {
    if (data[i++] != 255)
      return false;
    while (i < size && data[i] == 255)
      ++i;
    if (size - i < 3)
      return false;
    uint8_t marker = data[i++];
    uint16_t length = AV_RB16(data + i);
    if (length < 2 || length > size - i || marker == 0xda || marker == 0xd9)
      return false;
    if (marker >= 0xc0 && marker <= 0xcf &&
        marker != 0xc4 && marker != 0xc8 && marker != 0xcc) {
      if (length < 8)
        return false;
      *height = AV_RB16(data + i + 3);
      *width = AV_RB16(data + i + 5);
      return *width > 0 && *height > 0;
    }
    i += length;
  }
  return false;
}

static int add_picture(AVFormatContext *output, MuxerFormat format,
                       const uint8_t *data, size_t size) {
  static const uint8_t png[] = {137, 80, 78, 71, 13, 10, 26, 10};
  bool is_png = size >= sizeof(png) && memcmp(data, png, sizeof(png)) == 0;
  bool is_jpeg = size >= 3 && data[0] == 255 && data[1] == 216 && data[2] == 255;
  if (!is_png && !is_jpeg)
    return AVERROR_INVALIDDATA;
  if (format == MUXER_WEBM) {
    av_log(output, AV_LOG_WARNING, "WebM output omits cover art\n");
    return 0;
  }
  if (size > 8 * 1024 * 1024 || output->nb_streams >= MAX_STREAMS)
    return AVERROR_INVALIDDATA;
  int width = 0, height = 0;
  if (!picture_dimensions(data, size, is_png, &width, &height))
    return AVERROR_INVALIDDATA;
  AVStream *art = avformat_new_stream(output, NULL);
  if (!art)
    return AVERROR(ENOMEM);
  if (format == MUXER_MATROSKA) {
    art->codecpar->codec_type = AVMEDIA_TYPE_ATTACHMENT;
    art->codecpar->extradata = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!art->codecpar->extradata)
      return AVERROR(ENOMEM);
    memcpy(art->codecpar->extradata, data, size);
    art->codecpar->extradata_size = (int)size;
    if (av_dict_set(&art->metadata, "filename", is_png ? "cover.png" : "cover.jpg", 0) < 0 ||
        av_dict_set(&art->metadata, "mimetype", is_png ? "image/png" : "image/jpeg", 0) < 0)
      return AVERROR(ENOMEM);
  } else {
    art->codecpar->width = width;
    art->codecpar->height = height;
    art->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    art->codecpar->codec_id = is_png ? AV_CODEC_ID_PNG : AV_CODEC_ID_MJPEG;
    art->disposition = AV_DISPOSITION_ATTACHED_PIC;
    int rc = av_new_packet(&art->attached_pic, (int)size);
    if (rc < 0)
      return rc;
    memcpy(art->attached_pic.data, data, size);
    art->attached_pic.stream_index = art->index;
    art->attached_pic.flags = AV_PKT_FLAG_KEY;
  }
  return 0;
}

static int normalize_tags(AVDictionary **metadata) {
  const char *const keys[][2] = {
      {"artist", "author"}, {"date", "year"}, {"comment", "description"},
  };
  for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); ++i) {
    if (av_dict_get(*metadata, keys[i][0], NULL, 0))
      continue;
    const AVDictionaryEntry *entry = av_dict_get(*metadata, keys[i][1], NULL, 0);
    if (entry && av_dict_set(metadata, keys[i][0], entry->value, 0) < 0)
      return AVERROR(ENOMEM);
  }
  return 0;
}

static int add_cover_file(AVFormatContext *output, const MuxerOptions *options) {
  if (!options->cover)
    return 0;
  const size_t capacity = 8 * 1024 * 1024 + 1;
  uint8_t *data = av_malloc(capacity);
  if (!data)
    return AVERROR(ENOMEM);
  size_t size = fread(data, 1, capacity, options->cover);
  int result = ferror(options->cover) ? AVERROR(EIO) :
               add_picture(output, options->format, data, size);
  av_free(data);
  if (result == AVERROR_INVALIDDATA) {
    av_log(output, AV_LOG_WARNING, "Ignoring unsupported cover image\n");
    return 0;
  }
  return result;
}

static int write_pictures(AVFormatContext *output) {
  for (unsigned i = 0; i < output->nb_streams; ++i) {
    const AVStream *stream = output->streams[i];
    if (!(stream->disposition & AV_DISPOSITION_ATTACHED_PIC))
      continue;
    AVPacket *packet = av_packet_clone(&stream->attached_pic);
    if (!packet)
      return AVERROR(ENOMEM);
    packet->pts = packet->dts = 0;
    int rc = av_interleaved_write_frame(output, packet);
    av_packet_free(&packet);
    if (rc < 0)
      return rc;
  }
  return 0;
}

static bool describe_sample_stream(MediaSample *sample, const AVStream *stream,
                                   MediaSampleRole role) {
  const AVCodecParameters *codec = stream->codecpar;
  if (codec->codec_id == AV_CODEC_ID_NONE ||
      codec->codec_tag == MKTAG('e', 'n', 'c', 'v') ||
      codec->codec_tag == MKTAG('e', 'n', 'c', 'a') ||
      (stream->disposition & AV_DISPOSITION_ATTACHED_PIC))
    return false;
#if LIBAVCODEC_VERSION_MAJOR >= 61
  if (av_packet_side_data_get(codec->coded_side_data, codec->nb_coded_side_data,
                              AV_PKT_DATA_ENCRYPTION_INIT_INFO) ||
      av_packet_side_data_get(codec->coded_side_data, codec->nb_coded_side_data,
                              AV_PKT_DATA_ENCRYPTION_INFO))
    return false;
#endif
  const char *name = avcodec_get_name(codec->codec_id);
  HlsSampleStream *out;
  switch (codec->codec_type) {
  case AVMEDIA_TYPE_VIDEO:
    out = &sample->av.video;
    if ((role != SAMPLE_VIDEO && role != SAMPLE_AV) || codec->width <= 0 || codec->height <= 0)
      return false;
    out->width = (uint32_t)codec->width;
    out->height = (uint32_t)codec->height;
    break;
  case AVMEDIA_TYPE_AUDIO:
    out = &sample->av.audio;
#if LIBAVCODEC_VERSION_MAJOR >= 59
    int channels = codec->ch_layout.nb_channels;
#else
    int channels = codec->channels;
#endif
    if ((role != SAMPLE_AUDIO && role != SAMPLE_AV) || codec->sample_rate <= 0 || channels <= 0)
      return false;
    out->sample_rate = (uint32_t)codec->sample_rate;
    out->channels = (uint32_t)channels;
    break;
  case AVMEDIA_TYPE_SUBTITLE:
    if (role != SAMPLE_SUBTITLE ||
        (codec->codec_id != AV_CODEC_ID_WEBVTT && codec->codec_id != AV_CODEC_ID_SUBRIP))
      return false;
    out = &sample->subtitle;
    break;
  default:
    return false;
  }
  if (out->codec[0] || strlen(name) >= sizeof(out->codec))
    return false;
  strcpy(out->codec, name);
  out->profile = codec->profile;
  return true;
}

static bool record_sample_packet(MuxerControl *control, const AVPacket *packet,
                                 const AVStream *stream) {
  if ((packet->flags & AV_PKT_FLAG_CORRUPT) || !packet->size ||
      av_packet_get_side_data(packet, AV_PKT_DATA_ENCRYPTION_INFO, NULL) ||
      av_packet_get_side_data(packet, AV_PKT_DATA_ENCRYPTION_INIT_INFO, NULL))
    return false;
  int64_t dts = packet->dts == AV_NOPTS_VALUE ? packet->pts : packet->dts;
  if (dts == AV_NOPTS_VALUE || stream->time_base.num <= 0 || stream->time_base.den <= 0)
    return false;
  dts = av_rescale_q(dts, stream->time_base, AV_TIME_BASE_Q);
  if (dts == INT64_MIN || dts == INT64_MAX)
    return false;
  HlsSampleStream *sample = &control->sample->av.audio;
  bool *seen = &control->saw_audio_packet;
  if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
    sample = &control->sample->av.video;
    seen = &control->saw_video_packet;
  } else if (stream->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
    sample = &control->sample->subtitle;
    seen = &control->saw_subtitle_packet;
    int64_t duration = av_rescale_q(packet->duration, stream->time_base, AV_TIME_BASE_Q);
    int64_t end = dts;
    if (duration <= 0 || !shift_time(&end, duration))
      return false;
    if (!*seen || end > control->sample->subtitle_end_us)
      control->sample->subtitle_end_us = end;
  }
  if (*seen && dts < sample->last_dts_us)
    return false;
  if (!*seen) {
    sample->first_dts_us = dts;
    *seen = true;
  }
  sample->last_dts_us = dts;
  return true;
}

static MuxerResult open_source(Source *source, const MuxerInput *input,
                               AVFormatContext *output,
                               MuxerControl *control, MediaSampleRole role) {
  source->media = avformat_alloc_context();
  source->io = file_io(input->file, false);
  source->packet = av_packet_alloc();
  if (!source->media || !source->io || !source->packet)
    return MUXER_IO_ERROR;
  source->media->pb = source->io;
  source->media->flags |= AVFMT_FLAG_CUSTOM_IO;
  source->media->io_open = deny_open;
  source->media->interrupt_callback = (AVIOInterruptCB){interrupted, control};
  source->media->max_streams = MAX_STREAMS;
  source->media->format_whitelist = av_strdup(
      "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,mpegts,aac,mp3,ogg,wav,srt,webvtt");
  if (!source->media->format_whitelist)
    return MUXER_IO_ERROR;
  if (avformat_open_input(&source->media, NULL, NULL, NULL) < 0 ||
      avformat_find_stream_info(source->media, NULL) < 0)
    return MUXER_INVALID_INPUT;
  if (!source->media->nb_streams ||
      source->media->nb_streams > MAX_STREAMS - output->nb_streams)
    return MUXER_INVALID_INPUT;
  if (control->sample && source->media->nb_streams > (role == SAMPLE_AV ? 2u : 1u))
    return MUXER_INVALID_INPUT;
  source->offset_us = input->offset_us;
  for (unsigned i = 0; i < source->media->nb_streams; ++i) {
    const AVStream *from = source->media->streams[i];
    source->stream_map[i] = -1;
    if (control->sample && !describe_sample_stream(control->sample, from, role))
      return MUXER_INVALID_INPUT;
    if (from->disposition & AV_DISPOSITION_ATTACHED_PIC) {
      if (from->attached_pic.size > 0) {
        int rc = add_picture(output, control->options->format, from->attached_pic.data,
                             from->attached_pic.size);
        if (rc == AVERROR_INVALIDDATA)
          av_log(output, AV_LOG_WARNING, "Ignoring unsupported source cover image\n");
        else if (rc < 0)
          return MUXER_IO_ERROR;
        else
          control->source_cover = true;
      }
      continue;
    }
    if (from->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT &&
        control->options->format == MUXER_WEBM) {
      av_log(output, AV_LOG_WARNING, "WebM output omits attachments\n");
      continue;
    }
    if (avformat_query_codec(output->oformat, from->codecpar->codec_id,
                            FF_COMPLIANCE_NORMAL) == 0)
      return MUXER_UNSUPPORTED;
    AVStream *to = avformat_new_stream(output, NULL);
    if (!to || avcodec_parameters_copy(to->codecpar, from->codecpar) < 0 ||
        av_dict_copy(&to->metadata, from->metadata, 0) < 0)
      return MUXER_IO_ERROR;
    if (input->language && input->language[0] &&
        av_dict_set(&to->metadata, "language", input->language, AV_DICT_DONT_OVERWRITE) < 0)
      return MUXER_IO_ERROR;
    source->stream_map[i] = to->index;
    to->codecpar->codec_tag = 0;
    to->time_base = from->time_base;
    to->avg_frame_rate = from->avg_frame_rate;
    to->sample_aspect_ratio = from->sample_aspect_ratio;
    to->disposition = from->disposition;
    if (input->metadata && (to->codecpar->codec_type == AVMEDIA_TYPE_AUDIO ||
                            to->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)) {
      const MuxerTrackMetadata *metadata = input->metadata;
      if ((metadata->title && metadata->title[0] &&
           av_dict_set(&to->metadata, "title", metadata->title, 0) < 0) ||
          (metadata->language && metadata->language[0] &&
           av_dict_set(&to->metadata, "language", metadata->language, 0) < 0))
        return MUXER_IO_ERROR;
      to->disposition &= ~(AV_DISPOSITION_DEFAULT | AV_DISPOSITION_FORCED);
      if (metadata->is_default)
        to->disposition |= AV_DISPOSITION_DEFAULT;
      if (metadata->forced)
        to->disposition |= AV_DISPOSITION_FORCED;
    }
  }
  if (control->sample && role == SAMPLE_AV && !control->sample->av.video.codec[0])
    return MUXER_INVALID_INPUT;
  if (av_dict_copy(&output->metadata, source->media->metadata, AV_DICT_DONT_OVERWRITE) < 0 ||
      copy_chapters(output, source) < 0)
    return MUXER_IO_ERROR;
  return MUXER_OK;
}

static int read_next(Source *source) {
  AVPacket *packet = source->packet;
  for (;;) {
    int rc = av_read_frame(source->media, packet);
    if (rc < 0)
      return rc;
    if (packet->stream_index < 0 ||
        (unsigned)packet->stream_index >= source->media->nb_streams)
      return AVERROR_INVALIDDATA;
    if (source->stream_map[packet->stream_index] >= 0)
      break;
    av_packet_unref(packet);
  }
  AVRational base = source->media->streams[packet->stream_index]->time_base;
  int64_t offset = av_rescale_q(source->offset_us, AV_TIME_BASE_Q, base);
  return shift_time(&packet->pts, offset) && shift_time(&packet->dts, offset)
             ? 0 : AVERROR_INVALIDDATA;
}

static bool earlier(const Source *lhs, const Source *rhs) {
  const AVPacket *a = lhs->packet;
  const AVPacket *b = rhs->packet;
  int64_t ta = a->dts == AV_NOPTS_VALUE ? a->pts : a->dts;
  int64_t tb = b->dts == AV_NOPTS_VALUE ? b->pts : b->dts;
  if (ta == AV_NOPTS_VALUE || tb == AV_NOPTS_VALUE)
    return ta == AV_NOPTS_VALUE && tb != AV_NOPTS_VALUE;
  return av_compare_ts(ta, lhs->media->streams[a->stream_index]->time_base,
                       tb, rhs->media->streams[b->stream_index]->time_base) < 0;
}

static MuxerResult copy_packets(AVFormatContext *output, Source *sources,
                               size_t count, MuxerControl *control) {
  bool ready[MAX_INPUTS];
  for (size_t i = 0; i < count; ++i) {
    int rc = read_next(&sources[i]);
    if (rc < 0 && rc != AVERROR_EOF)
      return MUXER_INVALID_INPUT;
    ready[i] = rc == 0;
  }
  while (!interrupted(control)) {
    size_t next = count;
    for (size_t i = 0; i < count; ++i)
      if (ready[i] && (next == count || earlier(&sources[i], &sources[next])))
        next = i;
    if (next == count)
      return MUXER_OK;
    Source *source = &sources[next];
    AVPacket *packet = source->packet;
    const AVStream *stream = source->media->streams[packet->stream_index];
    if (control->sample && !record_sample_packet(control, packet, stream))
      return MUXER_INVALID_INPUT;
    AVRational input_base = stream->time_base;
    packet->stream_index = source->stream_map[packet->stream_index];
    av_packet_rescale_ts(packet, input_base, output->streams[packet->stream_index]->time_base);
    packet->pos = -1;
    if (av_interleaved_write_frame(output, packet) < 0)
      return MUXER_IO_ERROR;
    int rc = read_next(source);
    if (rc < 0 && rc != AVERROR_EOF)
      return MUXER_INVALID_INPUT;
    ready[next] = rc == 0;
  }
  return MUXER_INTERRUPTED;
}

static bool compatible_epoch(const AVFormatContext *a, const AVFormatContext *b) {
  if (a->nb_streams != b->nb_streams)
    return false;
  for (unsigned i = 0; i < a->nb_streams; ++i) {
    const AVCodecParameters *x = a->streams[i]->codecpar, *y = b->streams[i]->codecpar;
    if (x->codec_type != y->codec_type || x->codec_id != y->codec_id ||
        x->format != y->format || x->width != y->width || x->height != y->height ||
        x->sample_rate != y->sample_rate ||
#if LIBAVCODEC_VERSION_MAJOR >= 59
        av_channel_layout_compare(&x->ch_layout, &y->ch_layout) != 0 ||
#else
        x->channel_layout != y->channel_layout || x->channels != y->channels ||
#endif
        x->extradata_size != y->extradata_size ||
        (x->extradata_size && memcmp(x->extradata, y->extradata, x->extradata_size)))
      return false;
  }
  return true;
}

static MuxerResult append_epoch(Source *source, AVFormatContext *output,
                                MuxerControl *control, int64_t *next_us) {
  int64_t origin = AV_NOPTS_VALUE, start = *next_us;
  while (!interrupted(control)) {
    int rc = read_next(source);
    if (rc == AVERROR_EOF)
      return origin == AV_NOPTS_VALUE ? MUXER_INVALID_INPUT : MUXER_OK;
    if (rc < 0)
      return MUXER_INVALID_INPUT;
    AVPacket *pkt = source->packet;
    int idx = pkt->stream_index;
    AVRational tb = source->media->streams[idx]->time_base;
    av_packet_rescale_ts(pkt, tb, AV_TIME_BASE_Q);
    if (pkt->dts == AV_NOPTS_VALUE || (pkt->flags & AV_PKT_FLAG_CORRUPT))
      return MUXER_INVALID_INPUT;
    if (origin == AV_NOPTS_VALUE)
      origin = pkt->dts;
    if (!shift_time(&pkt->dts, -origin) || !shift_time(&pkt->pts, -origin) ||
        !shift_time(&pkt->dts, start) || !shift_time(&pkt->pts, start))
      return MUXER_INVALID_INPUT;
    pkt->stream_index = source->stream_map[idx];
    AVRational output_base = output->streams[pkt->stream_index]->time_base;
    int64_t end = FFMAX(pkt->dts, pkt->pts);
    int64_t tick = av_rescale_q_rnd(1, output_base, AV_TIME_BASE_Q, AV_ROUND_UP);
    if (!shift_time(&end, FFMAX(pkt->duration, tick)))
      return MUXER_INVALID_INPUT;
    *next_us = FFMAX(*next_us, end);
    av_packet_rescale_ts(pkt, AV_TIME_BASE_Q, output_base);
    pkt->pos = -1;
    if (av_interleaved_write_frame(output, pkt) < 0)
      return MUXER_IO_ERROR;
  }
  return MUXER_INTERRUPTED;
}

static void close_source(Source *source) {
  av_packet_free(&source->packet);
  avformat_close_input(&source->media);
  free_io(&source->io);
}

static MuxerResult copy_media(const MuxerInput *inputs, size_t count,
                              FILE *output_file, const MuxerOptions *options,
                              int64_t timeout_us, MediaSample *sample,
                              const MediaSampleRole *roles, FILE *const *epochs, size_t epoch_count) {
  static const char *const formats[] = {"mp4", "matroska", "webm", "ipod", "mpegts"};
  if (!inputs || !count || count > MAX_INPUTS || !output_file || !options ||
      (unsigned)options->format >= sizeof(formats) / sizeof(*formats))
    return MUXER_INVALID_INPUT;
  for (size_t i = 0; i < count; ++i)
    if (!inputs[i].file || inputs[i].file == output_file)
      return MUXER_INVALID_INPUT;
  MuxerControl control = {.options = options, .sample = sample};
  if (timeout_us > 0)
    control.deadline = av_gettime_relative() + timeout_us;
  if (interrupted(&control))
    return MUXER_INTERRUPTED;
  AVFormatContext *output = NULL;
  Source sources[MAX_INPUTS] = {0};
  AVIOContext *io = file_io(output_file, true);
  MuxerResult result = MUXER_IO_ERROR;
  if (!io || avformat_alloc_output_context2(&output, NULL, formats[options->format], NULL) < 0)
    goto cleanup;
  output->pb = io;
  output->flags |= AVFMT_FLAG_CUSTOM_IO;
  output->io_open = deny_open;
  output->interrupt_callback = (AVIOInterruptCB){interrupted, &control};
  for (size_t i = 0; i < count; ++i) {
    result = open_source(&sources[i], &inputs[i], output, &control,
                         roles ? roles[i] : SAMPLE_AV);
    if (result != MUXER_OK)
      goto cleanup;
  }
  result = MUXER_IO_ERROR;
  if (normalize_tags(&output->metadata) < 0 ||
      (options->title && av_dict_set(&output->metadata, "title", options->title, AV_DICT_DONT_OVERWRITE) < 0) ||
      (options->artist && av_dict_set(&output->metadata, "artist", options->artist, AV_DICT_DONT_OVERWRITE) < 0))
    goto cleanup;
  if (options->format == MUXER_MATROSKA || options->format == MUXER_WEBM)
    av_opt_set(output->priv_data, "default_mode", "passthrough", 0);
  if (!control.source_cover && add_cover_file(output, options) < 0)
    goto cleanup;
  int rc = avformat_write_header(output, NULL);
  if (rc < 0) {
    result = io->error < 0 ? MUXER_IO_ERROR : MUXER_UNSUPPORTED;
    goto cleanup;
  }
  if (write_pictures(output) < 0)
    goto cleanup;
  if (epochs) {
    int64_t next_us = 0;
    result = append_epoch(&sources[0], output, &control, &next_us);
    for (size_t i = 1; i < epoch_count && result == MUXER_OK; ++i) {
      AVFormatContext *layout = NULL;
      Source source = {0};
      if (avformat_alloc_output_context2(&layout, NULL, formats[options->format], NULL) < 0) {
        result = MUXER_IO_ERROR;
        break;
      }
      result = open_source(&source, &(MuxerInput){.file = epochs[i]}, layout, &control, SAMPLE_AV);
      if (result == MUXER_OK && !compatible_epoch(sources[0].media, source.media))
        result = MUXER_UNSUPPORTED;
      if (result == MUXER_OK)
        result = append_epoch(&source, output, &control, &next_us);
      close_source(&source);
      avformat_free_context(layout);
    }
  } else {
    result = copy_packets(output, sources, count, &control);
  }
  if (result == MUXER_OK && sample &&
      (control.saw_audio_packet != !!sample->av.audio.codec[0] ||
       control.saw_video_packet != !!sample->av.video.codec[0] ||
       control.saw_subtitle_packet != !!sample->subtitle.codec[0]))
    result = MUXER_INVALID_INPUT;
  if (result == MUXER_OK) {
    rc = av_write_trailer(output);
    avio_flush(io);
    if (rc < 0 || io->error < 0 || fflush(output_file) != 0)
      result = MUXER_IO_ERROR;
  }
cleanup:
  if (interrupted(&control))
    result = MUXER_INTERRUPTED;
  for (size_t i = 0; i < count; ++i) {
    close_source(&sources[i]);
  }
  avformat_free_context(output);
  free_io(&io);
  return result;
}

MuxerResult muxer_join_epochs(FILE *const *epochs, size_t count, FILE *output,
                              const MuxerOptions *options) {
  if (!epochs || !count || !options)
    return MUXER_INVALID_INPUT;
  for (size_t i = 0; i < count; ++i)
    if (!epochs[i] || epochs[i] == output)
      return MUXER_INVALID_INPUT;
  MuxerInput first = {.file = epochs[0]};
  return copy_media(&first, 1, output, options, (int64_t)options->timeout_sec * AV_TIME_BASE,
                    NULL, NULL, epochs, count);
}

MuxerResult muxer_copy(const MuxerInput *inputs, size_t count, FILE *output_file,
                      const MuxerOptions *options) {
  int64_t timeout = options ? (int64_t)options->timeout_sec * AV_TIME_BASE : 0;
  return copy_media(inputs, count, output_file, options, timeout, NULL, NULL, NULL, 0);
}

MuxerResult media_mux_verified(const MuxerInput *inputs, const MediaSampleRole *roles,
                               size_t count, FILE *output, const MuxerOptions *options,
                               bool audio_expected) {
  if (!roles || count > 3 || !options)
    return MUXER_INVALID_INPUT;
  MediaSample actual = {0};
  int64_t timeout = (int64_t)options->timeout_sec * AV_TIME_BASE;
  MuxerResult result = copy_media(inputs, count, output, options, timeout, &actual, roles, NULL, 0);
  if (result == MUXER_OK && (actual.av.audio.codec[0] != '\0') != audio_expected)
    return MUXER_INVALID_INPUT;
  return result;
}

bool media_mux_sample(const MuxerInput *inputs, const MediaSampleRole *roles,
                      size_t count, FILE *output, MuxerFormat format,
                      const _Atomic bool *cancel, int timeout_ms, MediaSample *sample) {
  if (!sample)
    return false;
  *sample = (MediaSample){0};
  if (!roles || count > 3 || timeout_ms <= 0)
    return false;
  MediaSample verified = {0};
  MuxerOptions options = {.format = format, .cancel = cancel};
  if (copy_media(inputs, count, output, &options, (int64_t)timeout_ms * 1000,
                 &verified, roles, NULL, 0) != MUXER_OK)
    return false;
  *sample = verified;
  return true;
}

bool hls_mux_sample(FILE *primary, FILE *audio, FILE *output, bool audio_only,
                    const _Atomic bool *cancel, int timeout_ms, HlsSample *sample) {
  if (!sample)
    return false;
  *sample = (HlsSample){0};
  if (timeout_ms <= 0 || (audio_only && audio))
    return false;
  MediaSample verified;
  MuxerInput inputs[] = {{.file = primary}, {.file = audio}};
  MediaSampleRole roles[] = {audio_only ? SAMPLE_AUDIO : audio ? SAMPLE_VIDEO : SAMPLE_AV,
                             SAMPLE_AUDIO};
  if (!media_mux_sample(inputs, roles, audio ? 2 : 1, output, MUXER_MP4, cancel,
                        timeout_ms, &verified))
    return false;
  *sample = verified.av;
  return true;
}
