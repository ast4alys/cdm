// SPDX-License-Identifier: MIT
#ifndef ENGINE_HLS_H
#define ENGINE_HLS_H

#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "../core/download_record.h"

#define HLS_URL_MAX 2048
#define HLS_MAX_SEGMENTS 4096
#define HLS_MAX_MAPS 256
#define HLS_MAX_PLAYLIST_BYTES (1024 * 1024)
#define HLS_MAX_VARIANTS 32
#define HLS_MAX_AUDIO_RENDITIONS 16
#define HLS_MAX_SUBTITLE_RENDITIONS 16
#define HLS_SELECTION_MAX 64 /* includes the terminating NUL */
#define HLS_NO_MAP SIZE_MAX

typedef enum {
  HLS_OK = 0,
  HLS_INVALID,
  HLS_UNSUPPORTED,
  HLS_LIMIT,
  HLS_NO_MEMORY
} HlsResult;

typedef struct {
  bool encrypted; // AES-128 CBC, identity key format only
  char url[HLS_URL_MAX];
  unsigned char iv[16]; // explicit IV or sequence number, big endian
} HlsKey;

typedef struct {
  uint64_t start, length; // length zero means the entire resource
} HlsByteRange;

typedef struct {
  char url[HLS_URL_MAX];
  HlsByteRange range;
  HlsKey key; // snapshot at EXT-X-MAP; encrypted maps require explicit IV
} HlsMap;

typedef struct {
  char url[HLS_URL_MAX];
  double duration; // seconds
  uint64_t sequence, discontinuity_sequence;
  HlsByteRange range;
  HlsKey key; // snapshot at segment, independent of subsequent key rotations
  size_t map_index; // HLS_NO_MAP, or index into playlist maps
} HlsSegment;

/* Master-playlist catalog entries are metadata only. Array indexes are the
 * zero-based document-order ordinals used by selection IDs. */
typedef struct {
  char url[HLS_URL_MAX];
  uint64_t bandwidth; // bits/second
  uint32_t width, height; // zero when RESOLUTION was absent
  char codecs[256];
  char audio_group[128], subtitle_group[128];
} HlsVariant;

typedef enum { HLS_RENDITION_AUDIO, HLS_RENDITION_SUBTITLES } HlsRenditionKind;

typedef struct {
  HlsRenditionKind kind;
  char uri[HLS_URL_MAX]; // resolved URI; empty for muxed audio without URI
  char group_id[128], name[128], language[64];
  bool is_default, autoselect, forced;
} HlsRendition;

typedef struct {
  bool is_master, end_list;
  bool has_key_declaration, has_discontinuity_sequence;
  uint64_t version, target_duration,
      media_sequence; // target duration in seconds
  uint64_t
      selected_bandwidth; // bits/second; first variant wins equal bandwidth
  char selected_url[HLS_URL_MAX]; // master: caller fetches and parses this next
  size_t selected_audio, selected_subtitle; // SIZE_MAX when not explicitly selected
  size_t selected_variant; // master: index into variants
  HlsVariant variants[HLS_MAX_VARIANTS];
  size_t variant_count;
  HlsRendition audio_renditions[HLS_MAX_AUDIO_RENDITIONS];
  size_t audio_rendition_count;
  HlsRendition subtitle_renditions[HLS_MAX_SUBTITLE_RENDITIONS];
  size_t subtitle_rendition_count;
  HlsSegment *segments;
  size_t segment_count;
  HlsMap *maps;
  size_t map_count;
  char stream_digest[65]; // populated only by the strict manifest reader
} HlsPlaylist;

/* Pure, bounded parser: no I/O, no global mutable state. HTTP(S) URIs only.
 * Initialize out to zero (or free its prior value) before use. On failure out
 * stays zero; optional error contains a bounded description without URLs.
 * Media playlists need TARGETDURATION and at least one segment; ENDLIST is
 * reported, not required (live capture/reload is a downloader policy).
 * Byte ranges and discontinuity sequence markers are supported. I-frame-only and DRM are
 * unsupported. Unknown advisory tags are ignored per RFC 8216; no live/LL-HLS
 * reconstruction. Master catalogs retain at most 32 video variants, 16 audio
 * renditions and 16 subtitle renditions; exceeding a bound returns HLS_LIMIT.
 */
HlsResult hls_parse(const char *text, size_t length, const char *base_url,
                    HlsPlaylist *out, char *error, size_t error_size);
void hls_playlist_free(HlsPlaylist *playlist);

const char *hls_selection_extension(const char *selection);

/* Select a master variant by "v<ordinal>.<bandwidth>" (for example,
 * "v2.1400000"). The ordinal is the variant's document-order catalog index.
 * Both ordinal and bandwidth must match; stale/unknown IDs return HLS_INVALID
 * without changing the current selection. An empty ID restores automatic
 * highest-bandwidth/first-on-tie selection. This is a pure metadata operation:
 * it performs no I/O and never interprets a selection as a URL.
 */
HlsResult hls_select_variant(HlsPlaylist *playlist, const char *video_id,
                             char *error, size_t error_size);

/* Serialize the public, nonsecret master catalog as UTF-8 JSON. The schema has
 * video, audio and subtitles arrays. Each entry includes its contract ID
 * (v<ordinal>.<bandwidth>, a<ordinal>, or s<ordinal>) and the metadata in the
 * public structs. required receives the byte count excluding the NUL, including
 * on HLS_LIMIT. Pass NULL/0 to query the size. A short output is NUL-terminated
 * but truncated; no allocation or I/O is performed.
 */
HlsResult hls_catalog_json(const HlsPlaylist *playlist, char *output,
                           size_t capacity, size_t *required);

/* RequestOptions.site_format_id carries the compact selection descriptor
 * "v<ordinal>.<bandwidth>|a<ordinal>|s<ordinal>" (at most 63 characters).
 * Components are optional; the canonical order is video, audio, subtitles.
 * Native remux builds support matching alternate audio and WebVTT
 * subtitle renditions with a common timestamp translation. Empty selects the automatic highest-bandwidth variant.
 */
struct Download;
struct CurlStreamBudget;
typedef struct {
  char codec[32];
  uint32_t width, height;
  uint32_t sample_rate, channels;
  int profile;
  int64_t first_dts_us, last_dts_us;
} HlsSampleStream;

typedef struct {
  HlsSampleStream video, audio;
} HlsSample;

typedef struct {
  char selection[HLS_SELECTION_MAX];
  char extension[8];
  char audio_language[64], audio_name[128];
  uint64_t bandwidth;
  double duration;
  HlsSample sample;
  char stream_layout[STREAM_LAYOUT_SIZE];
} HlsVerifiedChoice;

typedef bool (*HlsPreflightGet)(void *context, struct CurlStreamBudget *budget,
                                const char *url, uint64_t start, uint64_t count,
                                unsigned char *buffer, size_t capacity,
                                size_t *length);

/* NULL/empty selection chooses the highest verified video and default audio.
 * A nonempty selection must name one exact catalog tuple. */
void stream_layout_init(char layout[STREAM_LAYOUT_SIZE]);
bool stream_layout_matches(const char *layout, unsigned part, const void *data, size_t bytes);
bool stream_layout_set(char layout[STREAM_LAYOUT_SIZE], unsigned part, const void *data, size_t bytes);
bool hls_stream_layout_matches(struct CurlStreamBudget *budget, const char *selection,
                               const char *layout);
/* Engine-level read seam. The reader consumes the supplied shared budget. */
bool hls_preflight_read(struct CurlStreamBudget *budget, const char *selection,
                        HlsVerifiedChoice *choice, HlsPreflightGet get,
                        void *context);

/* Packet-copy sample verification. Files are private seekable scratch inputs. */
bool hls_mux_sample(FILE *primary, FILE *audio, FILE *output, bool audio_only,
                    const _Atomic bool *cancel, int timeout_ms,
                    HlsSample *sample);
/* Bounded anonymous manifest GET shared by HLS and DASH preflight. */
bool hls_fetch_stream_manifest(struct CurlStreamBudget *budget, const char *url,
                               unsigned char *buffer, size_t capacity,
                               size_t *length);
/* VOD engine; same return convention as engine_run_download. */
int hls_run_download(struct Download *download);
/* Shared manifest/asset transfer for DASH: no queue/DB completion or remux.
 * Uses parent's cancellation/context/progress and retains track resume state
 * until the caller durably publishes all outputs. Caller owns playlist.
 * last_track starts the finishing phase when downloads for this track end. */
#ifdef _WIN32
struct MediaStage;
int hls_run_asset_playlist(struct Download *download, struct MediaStage *stage,
                           const char *destination,
#else
int hls_run_asset_playlist(struct Download *download, const char *destination,
#endif
                           const HlsPlaylist *playlist, const char *fingerprint,
                           uint64_t *bytes, bool last_track);
int hls_fetch_manifest(struct Download *download, unsigned char *buffer,
                       size_t capacity, size_t *length, char *base,
                       char *fingerprint);
#ifndef _WIN32
/* Non-active download only; refuses a locked or unowned staging directory. */
void hls_discard_state(const char *destination);
#endif
#endif
