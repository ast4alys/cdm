// SPDX-License-Identifier: MIT
#include "../src/engine/hls.h"
#include "../src/platform/curl_stream.h"
#include <criterion/criterion.h>
#include <stdlib.h>
#include <string.h>

#define PREFLIGHT_ROOT "https://example.invalid/root.m3u8"

typedef struct {
  const char *path;
  const void *body;
  size_t length;
  bool ranges, reject_range;
  unsigned hits;
} Resource;

typedef struct {
  Resource resources[32];
  size_t count;
  unsigned requests;
  size_t bytes;
} PreflightOrigin;

static void add_resource(PreflightOrigin *origin, const char *path,
                         const void *body, size_t length, bool ranges) {
  cr_assert_lt(origin->count, sizeof(origin->resources) / sizeof(Resource));
  origin->resources[origin->count++] =
      (Resource){.path = path, .body = body, .length = length, .ranges = ranges};
}

static void add_text(PreflightOrigin *origin, const char *path, const char *text) {
  add_resource(origin, path, text, strlen(text), false);
}

static bool read_resource(void *context, CurlStreamBudget *budget,
                          const char *url, uint64_t start, uint64_t count,
                          unsigned char *buffer, size_t capacity, size_t *length) {
  PreflightOrigin *origin = context;
  static const char prefix[] = "https://example.invalid";
  cr_assert(strncmp(url, prefix, strlen(prefix)) == 0, "%s", url);
  *length = 0;
  cr_assert(budget->requests_left && budget->bytes_left);
  budget->requests_left--;
  origin->requests++;
  for (size_t i = 0; i < origin->count; i++) {
    Resource *resource = &origin->resources[i];
    if (strcmp(resource->path, url + strlen(prefix)) != 0)
      continue;
    resource->hits++;
    if (!!count != resource->ranges || resource->reject_range ||
        start > resource->length || count > resource->length - start)
      return false;
    size_t bytes = count ? (size_t)count : resource->length;
    if (bytes > capacity || bytes > budget->bytes_left)
      return false;
    memcpy(buffer, (const unsigned char *)resource->body + start, bytes);
    budget->bytes_left -= bytes;
    origin->bytes += bytes;
    *length = bytes;
    return true;
  }
  return false;
}

static size_t fixture(const char *name, unsigned char *data, size_t capacity) {
  char path[4096];
  int n = snprintf(path, sizeof(path), CDM_TEST_FIXTURE_DIR "/%s", name);
  cr_assert(n > 0 && (size_t)n < sizeof(path));
  FILE *file = fopen(path, "rb");
  cr_assert_not_null(file, "%s", path);
  size_t size = fread(data, 1, capacity, file);
  cr_assert(feof(file) && !ferror(file) && size);
  fclose(file);
  return size;
}

static const char one_segment[] = "#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
    "#EXTINF:1,\nclip.mp4\n#EXT-X-ENDLIST\n";
static const char audio_list[] = "#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
    "#EXTINF:1,\naudio.m4a\n#EXT-X-ENDLIST\n";

static bool preflight(PreflightOrigin *origin, const char *selection,
                      HlsVerifiedChoice *choice) {
  CurlStreamBudget budget = curl_stream_budget(PREFLIGHT_ROOT, NULL);
  return hls_preflight_read(&budget, selection, choice, read_resource, origin);
}

/* Change the fixture's video and audio decode times, in their own timescales. */
static void shift_fragment(unsigned char *data, size_t size, uint32_t video,
                           uint32_t audio) {
  uint32_t times[] = {video, audio};
  size_t track = 0;
  for (size_t i = 0; i + 16 <= size; i++) {
    if (memcmp(data + i, "tfdt\x01\0\0\0", 8) != 0)
      continue;
    cr_assert_lt(track, 2);
    uint32_t time = times[track++];
    for (unsigned byte = 0; byte < 4; byte++)
      data[i + 12 + byte] = (unsigned char)(time >> (24 - 8 * byte));
  }
  cr_assert_eq(track, 2);
}

Test(hls_preflight, finite_in_band_proof_and_byte_budget) {
  PreflightOrigin origin = {0};
  unsigned char media[8192];
  size_t size = fixture("remux/fragmented.mp4", media, sizeof(media));
  add_text(&origin, "/root.m3u8", one_segment);
  add_resource(&origin, "/clip.mp4", media, size, false);
  HlsVerifiedChoice choice = {0};
  CurlStreamBudget budget = curl_stream_budget(PREFLIGHT_ROOT, NULL);
  size_t bytes = budget.bytes_left;
  cr_assert(hls_preflight_read(&budget, NULL, &choice, read_resource, &origin));
  cr_assert_str_eq(choice.extension, ".mp4");
  cr_assert_str_eq(choice.sample.video.codec, "mpeg4");
  cr_assert_str_eq(choice.sample.audio.codec, "aac");
  cr_assert_eq(choice.sample.video.width, 32);
  cr_assert_eq(choice.sample.video.height, 32);
  cr_assert_eq(origin.requests, 2);
  cr_assert_eq(budget.requests_left, 14);
  cr_assert_eq(bytes - budget.bytes_left, strlen(one_segment) + size);

  budget = curl_stream_budget(PREFLIGHT_ROOT, NULL);
  budget.bytes_left = strlen(one_segment) + size - 1;
  cr_assert_not(hls_preflight_read(&budget, NULL, &choice, read_resource, &origin));
  cr_assert_eq(choice.extension[0], 0);
  budget = curl_stream_budget(PREFLIGHT_ROOT, NULL);
  budget.requests_left = 1;
  cr_assert_not(hls_preflight_read(&budget, NULL, &choice, read_resource, &origin));
  cr_assert_eq(budget.requests_left, 0);
  budget = curl_stream_budget(PREFLIGHT_ROOT, NULL);
  budget.deadline_ms = 0;
  unsigned before = origin.requests;
  cr_assert_not(hls_preflight_read(&budget, NULL, &choice, read_resource, &origin));
  cr_assert_eq(origin.requests, before);
}

Test(hls_preflight, skips_broken_high_variant_and_verifies_exact_alternate_audio) {
  static const char master[] = "#EXTM3U\n"
      "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"g\",NAME=\"Other\",LANGUAGE=\"de\",URI=\"other.m3u8\"\n"
      "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"g\",NAME=\"Main\",LANGUAGE=\"en\",DEFAULT=YES,URI=\"audio.m3u8\"\n"
      "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"wrong\",NAME=\"Wrong\",URI=\"wrong.m3u8\"\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=100,RESOLUTION=640x480,CODECS=\"avc1.640028\",AUDIO=\"g\"\nvideo.m3u8\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=200,RESOLUTION=1920x1080,AUDIO=\"g\"\nbroken.m3u8\n";
  unsigned char video[4096], audio[8192];
  size_t video_size = fixture("sabr/video.mp4", video, sizeof(video));
  size_t audio_size = fixture("sabr/audio.m4a", audio, sizeof(audio));
  PreflightOrigin origin = {0};
  add_text(&origin, "/root.m3u8", master);
  add_text(&origin, "/video.m3u8", one_segment);
  add_resource(&origin, "/clip.mp4", video, video_size, false);
  add_text(&origin, "/audio.m3u8", audio_list);
  add_resource(&origin, "/audio.m4a", audio, audio_size, false);
  add_text(&origin, "/other.m3u8", audio_list);
  HlsVerifiedChoice choice = {0};
  cr_assert(preflight(&origin, NULL, &choice));
  cr_assert_str_eq(choice.selection, "v0.100|a1");
  cr_assert_str_eq(choice.sample.video.codec, "mpeg4");
  cr_assert_eq(choice.sample.video.width, 16);
  cr_assert_eq(choice.sample.video.height, 16);
  cr_assert_str_eq(choice.sample.audio.codec, "aac");
  cr_assert_str_eq(choice.audio_language, "en");
  cr_assert_eq(origin.requests, 6);
  cr_assert_eq(origin.bytes, strlen(master) + strlen(one_segment) + strlen(audio_list) + video_size + audio_size);
  cr_assert(preflight(&origin, "v0.100|a0", &choice));
  cr_assert_str_eq(choice.audio_language, "de");
  unsigned before = origin.requests;
  cr_assert_not(preflight(&origin, "v0.100|a2", &choice));
  cr_assert_eq(origin.requests, before + 1);
  origin.resources[4].path = "/missing-audio.m4a";
  cr_assert_not(preflight(&origin, NULL, &choice));
  cr_assert_eq(choice.extension[0], 0);
}

Test(hls_preflight, initialization_and_ranges_are_required) {
  static const char packed[] = "#EXTM3U\n#EXT-X-VERSION:6\n"
      "#EXT-X-TARGETDURATION:1\n#EXT-X-MAP:URI=\"init.mp4\",BYTERANGE=\"1325@0\"\n"
      "#EXTINF:1,\n#EXT-X-BYTERANGE:3932@1325\npart.mp4\n#EXT-X-ENDLIST\n";
  unsigned char media[8192];
  size_t size = fixture("remux/fragmented.mp4", media, sizeof(media));
  PreflightOrigin origin = {0};
  add_text(&origin, "/root.m3u8", packed);
  add_resource(&origin, "/init.mp4", media, size, true);
  add_resource(&origin, "/part.mp4", media, size, true);
  HlsVerifiedChoice choice = {0};
  cr_assert(preflight(&origin, NULL, &choice));
  cr_assert_eq(origin.requests, 3);
  cr_assert_eq(origin.bytes, strlen(packed) + 5257);
  origin.resources[2].reject_range = true;
  cr_assert_not(preflight(&origin, NULL, &choice));
  origin.resources[2].reject_range = false;
  origin.resources[1].path = "/missing-init.mp4";
  cr_assert_not(preflight(&origin, NULL, &choice));
}

Test(hls_preflight, checks_both_ranges_and_rejects_reset_timestamps) {
  static const char playlist[] = "#EXTM3U\n#EXT-X-VERSION:6\n"
      "#EXT-X-TARGETDURATION:1\n#EXT-X-MAP:URI=\"packed.mp4\",BYTERANGE=\"1325@0\"\n"
      "#EXTINF:1,\n#EXT-X-BYTERANGE:3932@1325\npacked.mp4\n"
      "#EXTINF:1,\n#EXT-X-BYTERANGE:3932\npacked.mp4\n#EXT-X-ENDLIST\n";
  unsigned char packed[10000];
  cr_assert_geq(fixture("remux/fragmented.mp4", packed, sizeof(packed)), 5257);
  memcpy(packed + 5257, packed + 1325, 3932);
  shift_fragment(packed + 5257, 3932, 12800, 44100);
  PreflightOrigin origin = {0};
  add_text(&origin, "/root.m3u8", playlist);
  add_resource(&origin, "/packed.mp4", packed, 5257 + 3932, true);
  HlsVerifiedChoice choice = {0};
  cr_assert(preflight(&origin, NULL, &choice));
  cr_assert_eq(origin.resources[1].hits, 3);
  cr_assert_eq(origin.bytes, strlen(playlist) + 5257 + 3932);
  memcpy(packed + 5257, packed + 1325, 3932);
  cr_assert_not(preflight(&origin, NULL, &choice));
  cr_assert_eq(choice.extension[0], 0);
}

Test(hls_preflight, ranks_verified_resolution_ahead_of_claimed_resolution) {
  static const char master[] = "#EXTM3U\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=100,RESOLUTION=16x16\nbig.m3u8\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=200,RESOLUTION=1920x1080\nsmall.m3u8\n";
  unsigned char big[8192], small[4096];
  size_t big_size = fixture("remux/fragmented.mp4", big, sizeof(big));
  size_t small_size = fixture("sabr/video.mp4", small, sizeof(small));
  PreflightOrigin origin = {0};
  add_text(&origin, "/root.m3u8", master);
  add_text(&origin, "/big.m3u8", one_segment);
  add_text(&origin, "/small.m3u8", "#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
                                   "#EXTINF:1,\nsmall.mp4\n#EXT-X-ENDLIST\n");
  add_resource(&origin, "/clip.mp4", big, big_size, false);
  add_resource(&origin, "/small.mp4", small, small_size, false);
  HlsVerifiedChoice choice = {0};
  cr_assert(preflight(&origin, NULL, &choice));
  cr_assert_str_eq(choice.selection, "v0.100");
  cr_assert_eq(choice.sample.video.width, 32);
}

Test(hls_preflight, rejects_in_band_audio_far_outside_video_timeline) {
  unsigned char media[8192];
  size_t size = fixture("remux/fragmented.mp4", media, sizeof(media));
  shift_fragment(media, size, 0, 44100 * 5);
  PreflightOrigin origin = {0};
  add_text(&origin, "/root.m3u8", one_segment);
  add_resource(&origin, "/clip.mp4", media, size, false);
  HlsVerifiedChoice choice = {0};
  cr_assert_not(preflight(&origin, NULL, &choice));
  cr_assert_eq(choice.extension[0], 0);
}

Test(hls_preflight, proves_only_selected_grouped_webvtt_with_a_common_clock) {
  const char master[] = "#EXTM3U\n#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"sub\",NAME=\"French\","
      "LANGUAGE=\"fra\",URI=\"cc.m3u8\"\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=100,SUBTITLES=\"sub\"\nvideo.m3u8\n";
  const char captions[] = "#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
      "#EXTINF:0.2,\na.vtt\n#EXTINF:0.2,\nb.vtt\n#EXT-X-ENDLIST\n";
  const char first[] = "WEBVTT\nX-TIMESTAMP-MAP=LOCAL:00:00.000,MPEGTS:9000\n"
      "\n00:00.000 --> 00:00.100\nPremier\n";
  const char last[] = "WEBVTT\nX-TIMESTAMP-MAP=MPEGTS:27000,LOCAL:00:00.200\n"
      "\n00:00.200 --> 00:00.300\nDeuxième\n";
  const char wrong[] = "WEBVTT\nX-TIMESTAMP-MAP=LOCAL:00:00.000,MPEGTS:27000\n"
      "\n00:00.200 --> 00:00.300\nDeuxième\n";
  unsigned char video[4096];
  size_t size = fixture("sabr/video.mp4", video, sizeof(video));
  PreflightOrigin origin = {0};
  add_text(&origin, "/root.m3u8", master);
  add_text(&origin, "/video.m3u8", one_segment);
  add_resource(&origin, "/clip.mp4", video, size, false);
  add_text(&origin, "/cc.m3u8", captions);
  add_text(&origin, "/a.vtt", first);
  add_text(&origin, "/b.vtt", last);
  HlsVerifiedChoice choice = {0};
  cr_assert(preflight(&origin, NULL, &choice));
  cr_assert_str_eq(choice.selection, "v0.100");
  cr_assert_str_eq(choice.extension, ".mp4");
  cr_assert_eq(origin.resources[3].hits, 0);
  cr_assert(preflight(&origin, "v0.100|s0", &choice));
  cr_assert_str_eq(choice.selection, "v0.100|s0");
  cr_assert_str_eq(choice.extension, ".mkv");
  cr_assert_eq(origin.resources[4].hits, 1);
  cr_assert_eq(origin.resources[5].hits, 1);
  origin.resources[5].body = wrong;
  origin.resources[5].length = strlen(wrong);
  cr_assert_not(preflight(&origin, "v0.100|s0", &choice));
  cr_assert_eq(choice.extension[0], 0);
  const char overlong[] = "WEBVTT\nX-TIMESTAMP-MAP=MPEGTS:9000,LOCAL:00:00.000\n"
      "\n00:00.200 --> 00:30.300\nDeuxième\n";
  origin.resources[5].body = overlong;
  origin.resources[5].length = strlen(overlong);
  cr_assert_not(preflight(&origin, "v0.100|s0", &choice));
  cr_assert_eq(choice.extension[0], 0);
}

Test(hls_preflight, rejects_inaccessible_end_and_unsupported_graphs) {
  static const char *const playlists[] = {
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nclip.mp4\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-DISCONTINUITY\n#EXTINF:1,\nclip.mp4\n#EXT-X-ENDLIST\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-KEY:METHOD=NONE\n#EXTINF:1,\nclip.mp4\n#EXT-X-ENDLIST\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-KEY:METHOD=AES-128,URI=\"key\"\n#EXTINF:1,\nclip.mp4\n#EXT-X-ENDLIST\n",
      "#EXTM3U\n#EXT-X-SESSION-KEY:METHOD=AES-128,URI=\"key\"\n#EXT-X-STREAM-INF:BANDWIDTH=123\nclean.m3u8\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nclip.mp4\n#EXTINF:1,\nhttps://cdn.example.invalid/middle.mp4\n#EXTINF:1,\nclip.mp4\n#EXT-X-ENDLIST\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nclip.mp4\n#EXTINF:1,\nmissing.mp4\n#EXT-X-ENDLIST\n",
  };
  const unsigned hits[] = {1, 1, 1, 1, 1, 1, 3};
  unsigned char media[8192];
  size_t size = fixture("remux/fragmented.mp4", media, sizeof(media));
  for (size_t i = 0; i < sizeof(hits) / sizeof(hits[0]); i++) {
    PreflightOrigin origin = {0};
    add_text(&origin, "/root.m3u8", playlists[i]);
    add_text(&origin, "/clean.m3u8", one_segment);
    add_resource(&origin, "/clip.mp4", media, size, false);
    HlsVerifiedChoice choice = {0};
    cr_assert_not(preflight(&origin, NULL, &choice), "playlist %zu", i);
    cr_assert_eq(origin.requests, hits[i], "playlist %zu", i);
    cr_assert_eq(choice.extension[0], 0);
  }
}

static HlsPlaylist parse(const char *text) {
  HlsPlaylist result = {0};
  char error[128];
  cr_assert_eq(hls_parse(text, strlen(text),
                         "https://example.invalid/path/list.m3u8?q=1", &result,
                         error, sizeof(error)),
               HLS_OK, "%s", error);
  return result;
}

Test(hls, simple_relative_and_absolute_uris) {
  HlsPlaylist p =
      parse("#EXTM3U\r\n#EXT-X-VERSION:3\r\n#EXT-X-TARGETDURATION:8\r\n"
            "#EXT-X-MEDIA-SEQUENCE:42\r\n#EXTINF:7.5,title\r\n../one.ts?x=1\r\n"
            "#EXTINF:8,\r\n//cdn.example.invalid/two.ts\r\n#EXT-X-ENDLIST\r\n");
  cr_assert(!p.is_master);
  cr_assert(p.end_list);
  cr_assert_eq(p.version, 3);
  cr_assert_eq(p.target_duration, 8);
  cr_assert_eq(p.segment_count, 2);
  cr_assert_str_eq(p.segments[0].url, "https://example.invalid/one.ts?x=1");
  cr_assert_str_eq(p.segments[1].url, "https://cdn.example.invalid/two.ts");
  cr_assert_eq(p.segments[0].sequence, 42);
  cr_assert_eq(p.segments[1].sequence, 43);
  cr_assert_float_eq(p.segments[0].duration, 7.5, 0.0001);
  cr_assert_eq(p.segments[0].map_index, HLS_NO_MAP);
  hls_playlist_free(&p);
  cr_assert_eq(p.segment_count, 0);
  hls_playlist_free(&p);
}

Test(hls, stream_policy_checks_resolved_manifest_descendants) {
  const char *manifest = "https://example.invalid/path/list.m3u8?q=1";
  HlsPlaylist p = parse("#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
                        "#EXT-X-MAP:URI=\"init.mp4\"\n"
                        "#EXTINF:1,\npart.m4s?sig=token\n"
                        "#EXTINF:1,\n//cdn.example.invalid/last.m4s\n"
                        "#EXT-X-ENDLIST\n");
  cr_assert(curl_stream_url_allowed(manifest, p.maps[0].url));
  cr_assert(curl_stream_url_allowed(manifest, p.segments[0].url));
  cr_assert_not(curl_stream_url_allowed(manifest, p.segments[1].url));
  hls_playlist_free(&p);
}

Test(hls, master_selects_highest_and_handles_quoted_commas) {
  HlsPlaylist p = parse("#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=100,CODECS="
                        "\"avc1,mp4a\"\nlow.m3u8\n"
                        "#EXT-X-STREAM-INF:BANDWIDTH=900\n/high.m3u8\n"
                        "#EXT-X-STREAM-INF:BANDWIDTH=300\nmid.m3u8\n");
  cr_assert(p.is_master);
  cr_assert_eq(p.selected_bandwidth, 900);
  cr_assert_str_eq(p.selected_url, "https://example.invalid/high.m3u8");
  cr_assert_eq(p.segment_count, 0);
  hls_playlist_free(&p);
}

Test(hls, aes_keys_rotate_and_implicit_iv_uses_sequence) {
  HlsPlaylist p = parse(
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:258\n"
      "#EXT-X-KEY:METHOD=AES-128,URI=\"keys/a,key\"\n#EXTINF:1,\na.ts\n"
      "#EXT-X-KEY:METHOD=AES-128,URI=\"/b.key\",IV=0x123\n#EXTINF:1,\nb.ts\n"
      "#EXT-X-KEY:METHOD=NONE\n#EXTINF:1,\nc.ts\n");
  cr_assert(p.segments[0].key.encrypted);
  cr_assert_str_eq(p.segments[0].key.url,
                   "https://example.invalid/path/keys/a,key");
  cr_assert_eq(p.segments[0].key.iv[14], 1);
  cr_assert_eq(p.segments[0].key.iv[15], 2);
  cr_assert_eq(p.segments[1].key.iv[14], 1);
  cr_assert_eq(p.segments[1].key.iv[15], 0x23);
  cr_assert(!p.segments[2].key.encrypted);
  hls_playlist_free(&p);
}

Test(hls, map_applies_until_changed_and_retains_its_key) {
  HlsPlaylist p = parse(
      "#EXTM3U\n#EXT-X-VERSION:6\n#EXT-X-TARGETDURATION:1\n"
      "#EXT-X-KEY:METHOD=AES-128,URI=\"key\",IV=0x1\n"
      "#EXT-X-MAP:URI=\"init.mp4\"\n#EXTINF:1,\na.m4s\n"
      "#EXT-X-KEY:METHOD=NONE\n#EXTINF:1,\nb.m4s\n"
      "#EXT-X-MAP:URI=\"other.mp4\"\n#EXTINF:1,\nc.m4s\n#EXT-X-ENDLIST\n");
  cr_assert_eq(p.map_count, 2);
  cr_assert_eq(p.segments[0].map_index, 0);
  cr_assert_eq(p.segments[1].map_index, 0);
  cr_assert_eq(p.segments[2].map_index, 1);
  cr_assert(p.maps[0].key.encrypted);
  cr_assert(!p.maps[1].key.encrypted);
  cr_assert_str_eq(p.maps[0].url, "https://example.invalid/path/init.mp4");
  hls_playlist_free(&p);
}

Test(hls, malformed_and_unsupported_inputs_fail_without_partial_output) {
  const char *bad[] = {
      "not a playlist",
      "#EXTM3U\n",
      "#EXTM3U\n#EXTINF:1,\na.ts\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\na.ts\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:NaN,\na.ts\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:2,\na.ts\n",
      "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-VERSION:3\n",
      "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1,BANDWIDTH=2\na.m3u8\n",
      "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\n",
      "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=18446744073709551616\na.m3u8\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-KEY:METHOD=AES-128\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-KEY:METHOD=AES-128,URI=\"x\","
      "IV=0xz\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-KEY:METHOD=AES-128,URI=\"x\"\n#"
      "EXT-X-MAP:URI=\"i\"\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nfile:///tmp/a\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\na.ts\n#EXT-X-MEDIA-"
      "SEQUENCE:5\n",
      "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXT-X-MEDIA-SEQUENCE:"
      "18446744073709551615\n"
      "#EXTINF:1,\na.ts\n#EXTINF:1,\nb.ts\n",
      "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=1\na.m3u8\n#EXT-X-TARGETDURATION:"
      "1\n"};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    HlsPlaylist p = {0};
    char error[128];
    cr_assert_neq(hls_parse(bad[i], strlen(bad[i]), "https://example.invalid/p",
                            &p, error, sizeof(error)),
                  HLS_OK, "case %zu", i);
    cr_assert_null(p.segments);
    cr_assert_null(p.maps);
    cr_assert_neq(error[0], '\0');
  }
  const char *unsupported[] = {
      "#EXTM3U\n#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"k\"\n",
      "#EXTM3U\n#EXT-X-KEY:METHOD=AES-128,URI=\"k\",KEYFORMAT=\"drm\"\n"};
  for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); i++) {
    HlsPlaylist p = {0};
    char error[128];
    cr_assert_eq(hls_parse(unsupported[i], strlen(unsupported[i]),
                           "https://example.invalid/p", &p, error,
                           sizeof(error)),
                 HLS_UNSUPPORTED);
    cr_assert_null(p.segments);
  }
}

Test(hls, bounded_input_rejects_nul_invalid_utf8_and_segment_limit) {
  HlsPlaylist p = {0};
  char error[128];
  const char nul[] = "#EXTM3U\n\0#EXTINF:1,\na.ts\n";
  cr_assert_eq(hls_parse(nul, sizeof(nul) - 1, "https://example.invalid/p", &p,
                         error, sizeof(error)),
               HLS_INVALID);
  const char invalid[] = "#EXTM3U\n# bad \xc0\x80\n";
  cr_assert_eq(hls_parse(invalid, sizeof(invalid) - 1,
                         "https://example.invalid/p", &p, error, sizeof(error)),
               HLS_INVALID);
  size_t capacity = 64 + (HLS_MAX_SEGMENTS + 1) * 20;
  char *text = malloc(capacity);
  cr_assert_not_null(text);
  strcpy(text, "#EXTM3U\n#EXT-X-TARGETDURATION:1\n");
  for (size_t i = 0; i <= HLS_MAX_SEGMENTS; i++)
    strcat(text, "#EXTINF:1,\na.ts\n");
  cr_assert_eq(hls_parse(text, strlen(text), "https://example.invalid/p", &p,
                         error, sizeof(error)),
               HLS_LIMIT);
  cr_assert_null(p.segments);
  free(text);
}

Test(hls, parses_discontinuity_between_segments) {
  HlsPlaylist p = parse("#EXTM3U\n#EXT-X-TARGETDURATION:1\n"
                        "#EXT-X-DISCONTINUITY-SEQUENCE:17\n#EXTINF:1,\na.ts\n"
                        "#EXT-X-DISCONTINUITY\n#EXTINF:1,\nb.ts\n");
  cr_assert_eq(p.segment_count, 2);
  hls_playlist_free(&p);
}

Test(hls, deterministic_variant_tie_query_resolution_and_live_marker) {
  HlsPlaylist master =
      parse("#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=50\nfirst.m3u8\n"
            "#EXT-X-STREAM-INF:BANDWIDTH=50\nsecond.m3u8\n");
  cr_assert_str_eq(master.selected_url,
                   "https://example.invalid/path/first.m3u8");
  hls_playlist_free(&master);
  HlsPlaylist live =
      parse("#EXTM3U\n#EXT-X-TARGETDURATION:1\n# comment\n"
            "#EXT-X-INDEPENDENT-SEGMENTS\n#EXTINF:0.5,\n?part=1#fragment\n");
  cr_assert(!live.end_list);
  cr_assert_str_eq(live.segments[0].url,
                   "https://example.invalid/path/list.m3u8?part=1");
  hls_playlist_free(&live);
}

Test(hls, argument_error_buffers_and_resource_limits) {
  HlsPlaylist p = {0};
  char tiny[1] = {'x'};
  cr_assert_eq(hls_parse(NULL, 0, NULL, &p, tiny, sizeof(tiny)), HLS_INVALID);
  cr_assert_eq(tiny[0], '\0');
  cr_assert_eq(hls_parse("x", HLS_MAX_PLAYLIST_BYTES + 1,
                         "https://example.invalid/p", &p, NULL, 0),
               HLS_LIMIT);
  size_t capacity = 64 + (HLS_MAX_MAPS + 1) * 32;
  char *text = malloc(capacity);
  cr_assert_not_null(text);
  strcpy(text, "#EXTM3U\n#EXT-X-TARGETDURATION:1\n");
  for (size_t i = 0; i <= HLS_MAX_MAPS; i++)
    strcat(text, "#EXT-X-MAP:URI=\"init.mp4\"\n");
  cr_assert_eq(
      hls_parse(text, strlen(text), "https://example.invalid/p", &p, NULL, 0),
      HLS_LIMIT);
  cr_assert_null(p.maps);
  free(text);
}

Test(hls, explicit_variant_selection_and_rendition_catalog) {
  HlsPlaylist p = parse(
      "#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"English\","
      "LANGUAGE=\"en\",URI=\"audio.m3u8\",DEFAULT=YES\n"
      "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"sub\",NAME=\"Captions\","
      "LANGUAGE=\"en\",URI=\"captions.m3u8\"\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=100,RESOLUTION=640x360,"
      "CODECS=\"avc1,mp4a\",AUDIO=\"aud\",SUBTITLES=\"sub\"\nlow.m3u8\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=900,RESOLUTION=1280x720,"
      "AUDIO=\"aud\",SUBTITLES=\"sub\"\nhigh.m3u8\n");
  cr_assert_eq(p.variant_count, 2);
  cr_assert_eq(p.audio_rendition_count, 1);
  cr_assert_eq(p.subtitle_rendition_count, 1);
  cr_assert_eq(p.variants[0].width, 640);
  cr_assert_eq(p.variants[1].height, 720);
  cr_assert_str_eq(p.variants[0].audio_group, "aud");
  char error[128];
  cr_assert_eq(hls_select_variant(&p, "v0.100", error, sizeof(error)), HLS_OK,
               "%s", error);
  cr_assert_str_eq(p.selected_url, "https://example.invalid/path/low.m3u8");
  cr_assert_eq(hls_select_variant(&p, "v0.900", error, sizeof(error)),
               HLS_INVALID);
  cr_assert_str_eq(p.selected_url, "https://example.invalid/path/low.m3u8",
               "stale selection must not change the current variant");
  cr_assert_eq(hls_select_variant(&p, "v0.100|a0|s0", error, sizeof(error)),
               HLS_OK, "%s", error);
  cr_assert_eq(hls_select_variant(&p, "v0.100|a1", error, sizeof(error)),
               HLS_INVALID);
  hls_playlist_free(&p);
}

Test(hls, protected_master_does_not_offer_its_clear_looking_child) {
  const char *manifest = "#EXTM3U\n"
      "#EXT-X-SESSION-KEY:METHOD=SAMPLE-AES,KEYFORMAT=\"com.apple.streamingkeydelivery\",URI=\"skd://fixture\"\n"
      "#EXT-X-STREAM-INF:BANDWIDTH=500\nvideo.m3u8\n";
  HlsPlaylist p = {0};
  char error[128] = "";
  HlsResult result = hls_parse(manifest, strlen(manifest), "https://example.invalid/master.m3u8",
                               &p, error, sizeof(error));
  hls_playlist_free(&p);
  cr_assert_eq(result, HLS_UNSUPPORTED);
  cr_assert_not_null(strstr(error, "DRM"));
}
