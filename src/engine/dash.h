// SPDX-License-Identifier: MIT
#ifndef ENGINE_DASH_H
#define ENGINE_DASH_H
#include "hls.h"
#include "muxer.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define DASH_URL_MAX 2048
#define DASH_MAX_SEGMENTS 4096
#define DASH_MAX_MANIFEST_BYTES (1024 * 1024)
#define DASH_MAX_VIDEO_REPRESENTATIONS 32
#define DASH_MAX_AUDIO_REPRESENTATIONS 16
#define DASH_MAX_TEXT_REPRESENTATIONS 16
#define DASH_SELECTION_MAX 64 /* includes the terminating NUL */
typedef enum {
  DASH_OK,
  DASH_INVALID,
  DASH_UNSUPPORTED,
  DASH_LIMIT,
  DASH_NO_MEMORY
} DashResult;
typedef struct {
  char url[DASH_URL_MAX];
  uint64_t range_start, range_length;
  uint64_t number, time, duration; /* duration/time in track timescale ticks */
} DashSegment;
typedef struct {
  bool present;
  bool uses_template, external_index, numbered, uses_timeline;
  char representation_id[256];
  uint64_t bandwidth; /* bits/second */
  size_t catalog_ordinal; /* ordinal among representations of this media kind */
  size_t adaptation_ordinal, representation_ordinal;
  uint64_t timescale, presentation_time_offset;
  uint64_t initialization_start, initialization_length;
  char initialization_url[DASH_URL_MAX]; /* empty when no initialization */
  DashSegment *segments;
  size_t segment_count;
} DashTrack;

/* Lightweight metadata for every recognized representation. Only the selected
 * representations materialize DashSegment arrays in DashManifest.video/audio.
 * catalog_ordinal is implicit in each media array's index; the adaptation and
 * representation ordinals additionally disambiguate duplicate XML id values. */
typedef struct {
  char representation_id[256];
  bool main_audio;
  uint64_t bandwidth, width, height;
  size_t adaptation_ordinal, representation_ordinal;
  char codecs[256], language[64], mime_type[128];
} DashRepresentation;

typedef struct DashManifest {
  struct DashManifest *next_period;
  double period_start;
  bool dynamic;
  double minimum_update_period;
  double
      duration; /* finite period duration in seconds, or zero if unspecified */
  DashTrack video, audio, subtitle; /* selected tracks; automatic is highest, first tie */
  DashRepresentation video_catalog[DASH_MAX_VIDEO_REPRESENTATIONS];
  size_t video_catalog_count;
  DashRepresentation audio_catalog[DASH_MAX_AUDIO_REPRESENTATIONS];
  size_t audio_catalog_count;
  DashRepresentation text_catalog[DASH_MAX_TEXT_REPRESENTATIONS];
  size_t text_catalog_count;
  /* Canonical descriptor for the tracks actually selected, including automatic
   * choices: v<ordinal>.<bandwidth>|a<ordinal>. It is mixed into resume state.
   */
  char selection[DASH_SELECTION_MAX];
} DashManifest;

/* Parse with an optional compact selection descriptor. Video IDs are
 * "v<zero-based-video-ordinal>.<bandwidth>", audio IDs are "a<ordinal>", and
 * subtitle IDs are "s<ordinal>". Components use canonical v|a|s order, with no
 * repeats; empty/NULL selects highest bandwidth independently for video/audio.
 * Both ordinal and bandwidth must match an explicit video ID. Audio matches its
 * ordinal. Unknown/stale IDs fail without falling back to another track.
 * Supported standalone text subtitles can be selected in native-muxer builds.
 * Other subtitle selections return DASH_UNSUPPORTED.
 * Selection descriptors are metadata only and are never treated as URLs.
 */
DashResult dash_parse_selected(const char *text, size_t length,
                               const char *base_url, const char *selection,
                               DashManifest *out, char *error,
                               size_t error_size);

/* Pure bounded UTF-8 XML parser, HTTP(S) URLs only, no entity/network loading.
 * Static and dynamic MPD snapshots, including consecutive periods; inherited BaseURL/SegmentTemplate/SegmentList
 * and self-contained SegmentBase. Supports byte ranges in explicit lists.
 * Supports Number/Time/RepresentationID/Bandwidth substitutions and timelines.
 * DRM and external indexes return a
 * clear unsupported error. Initialize out to zero/free before reuse; failure
 * zeros it. dash_parse() is the automatic-selection wrapper. Catalogs retain at
 * most 32 video, 16 audio and 16 text representations and return DASH_LIMIT on
 * overflow. Unselected representations never allocate segment arrays.
 */
DashResult dash_parse(const char *text, size_t length, const char *base_url,
                      DashManifest *out, char *error, size_t error_size);
bool dash_subtitle_supported(const DashRepresentation *entry);
void dash_manifest_free(DashManifest *manifest);

typedef struct {
  HlsVerifiedChoice media;
  char subtitle_codec[32], subtitle_language[64];
} DashVerifiedChoice;

bool dash_manifest_layout_matches(const char *layout, const unsigned char *xml,
                                  size_t length, const char *base, const char *selection);
bool dash_stream_layout_matches(struct CurlStreamBudget *budget, const char *layout);
bool dash_preflight_read(struct CurlStreamBudget *budget, const char *selection,
                         DashVerifiedChoice *choice, HlsPreflightGet get,
                         void *context);

typedef enum { SAMPLE_AV, SAMPLE_VIDEO, SAMPLE_AUDIO, SAMPLE_SUBTITLE } MediaSampleRole;
typedef struct {
  HlsSample av;
  HlsSampleStream subtitle;
  int64_t subtitle_end_us;
} MediaSample;

bool media_mux_sample(const MuxerInput *inputs, const MediaSampleRole *roles,
                      size_t count, FILE *output, MuxerFormat format,
                      const _Atomic bool *cancel, int timeout_ms, MediaSample *sample);
MuxerResult media_mux_verified(const MuxerInput *inputs, const MediaSampleRole *roles,
                               size_t count, FILE *output, const MuxerOptions *options,
                               bool audio_expected);

/* Shared staging used when DASH maps its tracks to the HLS asset layout. */
typedef struct {
  struct CurlStreamBudget *budget;
  HlsPreflightGet get;
  void *context;
  unsigned char *buffer;
  size_t capacity;
} PreflightReader;

typedef struct {
  FILE *first, *last;
  HlsSample first_info;
  int64_t last_video_dts_us;
  double duration;
} PreflightTrack;

int media_preflight_time_left(const PreflightReader *reader);
bool media_preflight_get(void *context, struct CurlStreamBudget *budget, const char *url,
                         uint64_t start, uint64_t count, unsigned char *buffer,
                         size_t capacity, size_t *length);
bool media_preflight_read(const PreflightReader *reader, const char *url,
                          HlsByteRange range, size_t limit, size_t *length);
bool media_preflight_mux(const PreflightReader *reader, const MuxerInput *inputs,
                         const MediaSampleRole *roles, size_t count, MuxerFormat format,
                         MediaSample *sample);
bool media_preflight_track(const PreflightReader *reader, const HlsPlaylist *playlist,
                           MediaSampleRole role, MuxerFormat format, PreflightTrack *track);
void media_preflight_close(PreflightTrack *track);
bool media_preflight_timing(const HlsSample *sample);
bool media_caption_timing(const MediaSample *sample, double duration);
bool media_webvtt_header(FILE *input, int64_t *offset);
struct Download;
int dash_run_download(struct Download *download);
void dash_discard_state(const char *destination);
#endif
