// SPDX-License-Identifier: MIT
#include "../src/engine/dash.h"
#include "../src/platform/curl_stream.h"
#include <criterion/criterion.h>
#include <string.h>

#define TEST_MPD "https://example.invalid/main.mpd"

typedef struct {
  const char *url;
  const void *data;
  size_t size;
} DashResource;

typedef struct {
  DashResource files[8];
  unsigned requests;
  size_t bytes;
} DashOrigin;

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

static bool read_dash(void *context, CurlStreamBudget *budget, const char *url,
                      uint64_t start, uint64_t count, unsigned char *data,
                      size_t capacity, size_t *bytes) {
  DashOrigin *origin = context;
  cr_assert(budget->requests_left && budget->bytes_left);
  budget->requests_left--;
  origin->requests++;
  *bytes = 0;
  const char *base = "https://example.invalid/";
  cr_assert(strncmp(base, url, strlen(base)) == 0);
  for (size_t i = 0; i < sizeof(origin->files) / sizeof(origin->files[0]); i++) {
    const DashResource *file = &origin->files[i];
    if (!file->url || strcmp(file->url, url + strlen(base)) != 0)
      continue;
    if (start > file->size || count > file->size - start)
      return false;
    size_t size = count ? (size_t)count : file->size;
    if (size > capacity || size > budget->bytes_left)
      return false;
    memcpy(data, (const char *)file->data + start, size);
    *bytes = size;
    origin->bytes += size;
    budget->bytes_left -= size;
    return true;
  }
  return false;
}

static bool verify_dash(DashOrigin *origin, const char *manifest, const char *id,
                        DashVerifiedChoice *choice) {
  origin->files[0] = (DashResource){"main.mpd", manifest, strlen(manifest)};
  origin->requests = 0;
  origin->bytes = 0;
  CurlStreamBudget budget = curl_stream_budget(TEST_MPD, NULL);
  return dash_preflight_read(&budget, id, choice, read_dash, origin);
}

Test(dash_preflight, verifies_template_list_and_self_contained_base) {
  const char *const layouts[] = {
      "<SegmentTemplate media='v$Number$.mp4' duration='1'/>",
      "<SegmentList><Initialization sourceURL='v1.mp4' range='0-844'/>"
      "<SegmentURL media='v1.mp4' mediaRange='845-1022'/></SegmentList>",
      "<BaseURL>v1.mp4</BaseURL><SegmentBase indexRange='1023-1089'>"
      "<Initialization range='0-844'/></SegmentBase>",
  };
  unsigned char video[4096];
  size_t size = fixture("sabr/video.mp4", video, sizeof(video));
  DashOrigin origin = {.files = {{0}, {"v1.mp4", video, size}}};
  for (size_t i = 0; i < sizeof(layouts) / sizeof(layouts[0]); i++) {
    char manifest[1024];
    snprintf(manifest, sizeof(manifest), "<MPD type='static' mediaPresentationDuration='PT1S'>"
        "<Period><AdaptationSet contentType='video'><Representation bandwidth='100'>"
        "%s</Representation></AdaptationSet></Period></MPD>", layouts[i]);
    DashVerifiedChoice proof = {0};
    cr_assert(verify_dash(&origin, manifest, NULL, &proof), "layout %zu", i);
    cr_assert_str_eq(proof.media.selection, "v0.100");
    cr_assert_str_eq(proof.media.extension, ".mp4");
    cr_assert_str_eq(proof.media.sample.video.codec, "mpeg4");
    cr_assert_eq(proof.media.sample.video.width, 16);
    cr_assert_eq(proof.media.sample.audio.codec[0], 0);
    cr_assert_eq(origin.requests, i == 1 ? 3 : 2);
    cr_assert_eq(origin.bytes, strlen(manifest) + (i == 1 ? 1023 : size));
  }
}

Test(dash_preflight, ranks_main_audio_and_proves_exact_container_and_subtitle) {
  const char manifest[] = "<MPD><Period><AdaptationSet mimeType='video/webm'>"
      "<Representation bandwidth='100'><BaseURL>video.webm</BaseURL><SegmentBase/>"
      "</Representation></AdaptationSet><AdaptationSet mimeType='audio/webm' lang='deu'>"
      "<Role schemeIdUri='urn:mpeg:dash:role:2011' value='alternate'/>"
      "<Representation bandwidth='300'><BaseURL>audio.webm</BaseURL><SegmentBase/>"
      "</Representation></AdaptationSet><AdaptationSet mimeType='audio/mp4' lang='eng'>"
      "<Role schemeIdUri='urn:mpeg:dash:role:2011' value='main'/>"
      "<Representation bandwidth='200'><BaseURL>audio.m4a</BaseURL><SegmentBase/>"
      "</Representation></AdaptationSet><AdaptationSet mimeType='text/vtt' lang='fra'>"
      "<Representation bandwidth='1'><BaseURL>captions.vtt</BaseURL><SegmentBase/>"
      "</Representation></AdaptationSet><AdaptationSet mimeType='application/x-srt' lang='eng'>"
      "<Representation bandwidth='1'><BaseURL>captions.srt</BaseURL><SegmentBase/>"
      "</Representation></AdaptationSet><AdaptationSet mimeType='text/vtt'>"
      "<Representation bandwidth='1'><SegmentList><SegmentURL media='captions.vtt'/>"
      "<SegmentURL media='second.vtt'/></SegmentList></Representation></AdaptationSet></Period></MPD>";
  unsigned char video[4096], opus[4096], aac[4096];
  static const char vtt[] = "WEBVTT\n\n00:00.000 --> 00:00.100\nSalut\n";
  static const char srt[] = "1\n00:00:00,000 --> 00:00:00,100\nHello\n";
  DashOrigin origin = {.files = {{0},
      {"video.webm", video, fixture("remux/video.webm", video, sizeof(video))},
      {"audio.webm", opus, fixture("sabr/audio.webm", opus, sizeof(opus))},
      {"audio.m4a", aac, fixture("sabr/audio.m4a", aac, sizeof(aac))},
      {"captions.vtt", vtt, sizeof(vtt) - 1}, {"captions.srt", srt, sizeof(srt) - 1}}};
  DashVerifiedChoice proof = {0};
  cr_assert(verify_dash(&origin, manifest, NULL, &proof));
  cr_assert_str_eq(proof.media.selection, "v0.100|a1");
  cr_assert_str_eq(proof.media.extension, ".mkv");
  cr_assert_str_eq(proof.media.sample.video.codec, "vp9");
  cr_assert_str_eq(proof.media.sample.audio.codec, "aac");
  cr_assert_str_eq(proof.media.audio_language, "eng");
  cr_assert_eq(proof.subtitle_codec[0], 0);
  cr_assert(verify_dash(&origin, manifest, "v0.100|a0", &proof));
  cr_assert_str_eq(proof.media.extension, ".webm");
  cr_assert_str_eq(proof.media.sample.audio.codec, "opus");
  cr_assert(verify_dash(&origin, manifest, "v0.100|a0|s0", &proof));
  cr_assert_eq(origin.requests, 4);
  cr_assert_eq(origin.bytes, strlen(manifest) + origin.files[1].size +
               origin.files[2].size + sizeof(vtt) - 1);
  cr_assert_str_eq(proof.media.extension, ".mkv");
  cr_assert_str_eq(proof.subtitle_codec, "webvtt");
  cr_assert_str_eq(proof.subtitle_language, "fra");
  cr_assert(verify_dash(&origin, manifest, "v0.100|a1|s1", &proof));
  cr_assert_str_eq(proof.subtitle_codec, "subrip");
  cr_assert_not(verify_dash(&origin, manifest, "v0.100|a1|s2", &proof));
  cr_assert_eq(origin.requests, 1);
  origin.files[3].url = "missing.m4a";
  cr_assert(verify_dash(&origin, manifest, NULL, &proof));
  cr_assert_str_eq(proof.media.selection, "v0.100|a0");
}

Test(dash_preflight, rejects_protection_dynamic_periods_and_external_indexes) {
  const char *const roots[] = {"<MPD><ContentProtection/><Period>",
      "<MPD><Period><ContentProtection/>", "<MPD type='dynamic'><Period>",
      "<MPD><Period/><Period>", "<MPD><Period>", "<MPD><Period>"};
  const char *const tracks[] = {"", "", "", "", "<ContentProtection/>",
      "<SegmentBase><RepresentationIndex sourceURL='external.sidx'/></SegmentBase>"};
  unsigned char video[4096];
  size_t size = fixture("sabr/video.mp4", video, sizeof(video));
  DashOrigin origin = {.files = {{0}, {"v.mp4", video, size}}};
  DashVerifiedChoice proof = {0};
  for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
    char manifest[1024];
    snprintf(manifest, sizeof(manifest), "%s<AdaptationSet contentType='video'>"
        "<Representation bandwidth='100'><BaseURL>v.mp4</BaseURL>%s%s"
        "</Representation></AdaptationSet></Period></MPD>", roots[i], tracks[i],
        i == 5 ? "" : "<SegmentBase/>");
    cr_assert_not(verify_dash(&origin, manifest, "v0.100", &proof));
    cr_assert_eq(origin.requests, 1, "manifest %zu", i);
  }
  /* A protected sample entry in an otherwise clear-looking MPD. */
  size_t tag = 0;
  for (size_t i = 0; i + 4 < size; i++)
    if (memcmp(video + i, "mp4v", 4) == 0) {
      tag = i;
      break;
    }
  cr_assert(tag);
  memcpy(video + tag, "encv", 4);
  cr_assert_not(verify_dash(&origin, "<MPD><Period><AdaptationSet contentType='video'>"
      "<Representation bandwidth='100'><BaseURL>v.mp4</BaseURL><SegmentBase/>"
      "</Representation></AdaptationSet></Period></MPD>", "v0.100", &proof));
  cr_assert_eq(origin.requests, 2);
  cr_assert_eq(proof.media.extension[0], 0);
}
static DashManifest parse_ok(const char *xml) {
  DashManifest out = {0};
  char error[128];
  cr_assert_eq(dash_parse(xml, strlen(xml),
                          "https://example.invalid/dir/main.mpd", &out, error,
                          sizeof(error)),
               DASH_OK, "%s", error);
  return out;
}
Test(dash, number_inheritance_and_selection) {
  DashManifest m = parse_ok(
      "<MPD xmlns='urn:mpeg:dash:schema:mpd:2011' "
      "mediaPresentationDuration='PT5S'><BaseURL>../media/</"
      "BaseURL><Period><AdaptationSet mimeType='video/mp4'><SegmentTemplate "
      "timescale='10' duration='20' startNumber='7' "
      "initialization='$RepresentationID$/init.mp4' "
      "media='$RepresentationID$/s-$Number%03d$-$Bandwidth$.m4s'/"
      "><Representation id='low' bandwidth='10'/><Representation id='high' "
      "bandwidth='20'/><Representation id='tie' "
      "bandwidth='20'/></AdaptationSet><AdaptationSet "
      "contentType='audio'><Representation id='audio' "
      "bandwidth='5'><SegmentList timescale='2' duration='2'><Initialization "
      "sourceURL='audio/init.mp4'/><SegmentURL "
      "media='audio/a.m4s'/><SegmentURL "
      "media='audio/b.m4s'/></SegmentList></Representation></AdaptationSet></"
      "Period></MPD>");
  cr_assert_eq(m.video.bandwidth, 20);
  cr_assert_str_eq(m.video.representation_id, "high");
  cr_assert_eq(m.video.segment_count, 3);
  cr_assert_str_eq(m.video.segments[0].url,
                   "https://example.invalid/media/high/s-007-20.m4s");
  cr_assert_str_eq(m.video.initialization_url,
                   "https://example.invalid/media/high/init.mp4");
  cr_assert_eq(m.video.segments[2].time, 40);
  cr_assert_eq(m.audio.segment_count, 2);
  cr_assert_eq(m.audio.timescale, 2);
  dash_manifest_free(&m);
}
Test(dash, stream_policy_checks_resolved_initialization_and_media) {
  const char *manifest = "https://example.invalid/dir/main.mpd";
  DashManifest m = parse_ok(
      "<MPD mediaPresentationDuration='PT2S'><Period>"
      "<AdaptationSet mimeType='video/mp4'><Representation id='video' "
      "bandwidth='10'><BaseURL>https://EXAMPLE.invalid:443/media/</BaseURL>"
      "<SegmentList timescale='1' duration='1'>"
      "<Initialization sourceURL='video.mp4' range='0-9'/>"
      "<SegmentURL media='video.mp4' mediaRange='10-19'/>"
      "<SegmentURL media='https://cdn.example.invalid/video.mp4' mediaRange='20-29'/>"
      "</SegmentList></Representation></AdaptationSet></Period></MPD>");
  cr_assert(curl_stream_url_allowed(manifest, m.video.initialization_url));
  cr_assert(curl_stream_url_allowed(manifest, m.video.segments[0].url));
  cr_assert_not(curl_stream_url_allowed(manifest, m.video.segments[1].url));
  dash_manifest_free(&m);
}
Test(dash, timeline_time_and_negative_repeat) {
  DashManifest m = parse_ok(
      "<MPD><Period duration='PT6S'><AdaptationSet "
      "contentType='video'><SegmentTemplate timescale='10' "
      "presentationTimeOffset='100' startNumber='4' "
      "media='s-$Time$.m4s'><SegmentTimeline><S t='100' d='20' r='1'/><S "
      "d='10' r='-1'/></SegmentTimeline></SegmentTemplate><Representation "
      "bandwidth='100' id='v'/></AdaptationSet></Period></MPD>");
  cr_assert_eq(m.video.segment_count, 4);
  cr_assert_eq(m.video.segments[0].time, 100);
  cr_assert_eq(m.video.segments[3].time, 150);
  cr_assert_eq(m.video.segments[3].number, 7);
  dash_manifest_free(&m);
  m = parse_ok(
      "<MPD><Period><AdaptationSet contentType='audio'><Representation "
      "bandwidth='1'><SegmentTemplate media='s-$Time$.m4s'><SegmentTimeline><S "
      "t='0' d='2' r='-1'/><S t='6' "
      "d='3'/></SegmentTimeline></SegmentTemplate></Representation></"
      "AdaptationSet></Period></MPD>");
  cr_assert_eq(m.audio.segment_count, 4);
  cr_assert_eq(m.audio.segments[3].time, 6);
  dash_manifest_free(&m);
}
Test(dash, list_timeline_and_relative_base) {
  DashManifest m = parse_ok(
      "<MPD><Period><BaseURL>v/</BaseURL><AdaptationSet "
      "contentType='video'><SegmentList timescale='100'><Initialization "
      "sourceURL='init.mp4'/><SegmentTimeline><S d='25' "
      "r='1'/></SegmentTimeline><SegmentURL media='a.m4s'/><SegmentURL "
      "media='b.m4s'/></SegmentList><Representation "
      "bandwidth='10'><BaseURL>../chosen/</BaseURL></Representation></"
      "AdaptationSet></Period></MPD>");
  cr_assert_str_eq(m.video.segments[1].url,
                   "https://example.invalid/dir/chosen/b.m4s");
  cr_assert_eq(m.video.segments[1].time, 25);
  dash_manifest_free(&m);
}
static void reject(const char *xml, DashResult expected) {
  DashManifest m = {0};
  char e[128];
  cr_assert_eq(dash_parse(xml, strlen(xml), "https://example.invalid/m.mpd", &m,
                          e, sizeof(e)),
               expected, "%s", e);
  cr_assert_not_null(e);
  cr_assert_neq(e[0], 0);
  cr_assert_null(m.video.segments);
  cr_assert_null(m.audio.segments);
}
Test(dash, equivalent_zero_period_starts) {
  DashManifest m = parse_ok(
      "<MPD><Period start='PT0.0S'><AdaptationSet contentType='video'>"
      "<Representation bandwidth='1'><SegmentList><SegmentURL media='v.mp4'/>"
      "</SegmentList></Representation></AdaptationSet></Period></MPD>");
  cr_assert_eq(m.video.segment_count, 1);
  dash_manifest_free(&m);
  m = parse_ok(
      "<MPD><Period start='PT0H0M0.000S'><AdaptationSet contentType='video'>"
      "<Representation bandwidth='1'><SegmentList><SegmentURL media='v.mp4'/>"
      "</SegmentList></Representation></AdaptationSet></Period></MPD>");
  cr_assert_eq(m.video.segment_count, 1);
  dash_manifest_free(&m);
  reject("<MPD><Period start='PT0.1S'/></MPD>", DASH_UNSUPPORTED);
}
Test(dash, unsupported_layouts) {
  reject("<MPD type='dynamic'><Period/></MPD>", DASH_UNSUPPORTED);
  reject("<MPD><Period/><Period/></MPD>", DASH_UNSUPPORTED);
  reject("<MPD><Period><AdaptationSet contentType='video'><Representation "
         "bandwidth='1'><SegmentBase/></Representation></AdaptationSet></"
         "Period></MPD>",
         DASH_UNSUPPORTED);
  reject("<MPD><Period><AdaptationSet "
         "contentType='video'><ContentProtection/><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_UNSUPPORTED);
  reject("<MPD><Period><AdaptationSet contentType='video'><Representation "
         "bandwidth='1'><SegmentList><SegmentURL media='x' "
         "indexRange='0-1'/></SegmentList></Representation></AdaptationSet></"
         "Period></MPD>",
         DASH_UNSUPPORTED);
}
Test(dash, xml_security_and_validation) {
  reject(
      "<!DOCTYPE MPD [<!ENTITY x SYSTEM 'file:///etc/passwd'>]><MPD>&x;</MPD>",
      DASH_UNSUPPORTED);
  reject("<MPD><Period></MPD>", DASH_INVALID);
  reject("<x:MPD xmlns:x='urn:foreign'><x:Period/></x:MPD>", DASH_INVALID);
  reject("<MPD><Period><AdaptationSet contentType='video'><Representation "
         "bandwidth='1'><SegmentList><SegmentURL "
         "media='file:///tmp/x'/></SegmentList></Representation></"
         "AdaptationSet></Period></MPD>",
         DASH_INVALID);
  reject("<MPD mediaPresentationDuration='PT1S'><Period><AdaptationSet "
         "contentType='video'><SegmentTemplate duration='0' "
         "media='x'/><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_INVALID);
  reject("<MPD><Period><AdaptationSet contentType='video'><SegmentTemplate "
         "media='x-$Bogus$'><SegmentTimeline><S "
         "d='1'/></SegmentTimeline></SegmentTemplate><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_UNSUPPORTED);
}
Test(dash, bounds_and_overflow) {
  reject("<MPD mediaPresentationDuration='PT5000S'><Period><AdaptationSet "
         "contentType='video'><SegmentTemplate duration='1' "
         "media='x-$Number$'/><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_LIMIT);
  reject("<MPD><Period><AdaptationSet contentType='video'><SegmentTemplate "
         "startNumber='18446744073709551615' "
         "media='x-$Number$'><SegmentTimeline><S d='1' "
         "r='1'/></SegmentTimeline></SegmentTemplate><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_INVALID);
  reject("<MPD><Period><AdaptationSet contentType='video'><SegmentTemplate "
         "media='x'><SegmentTimeline><S d='1' "
         "r='-1'/></SegmentTimeline></SegmentTemplate><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_UNSUPPORTED);
  char xml[] = "<MPD>\0</MPD>";
  DashManifest m = {0};
  cr_assert_eq(
      dash_parse(xml, sizeof(xml) - 1, "https://example.invalid/", &m, NULL, 0),
      DASH_INVALID);
}
Test(dash, simple_time_offset_and_overrides) {
  DashManifest m = parse_ok(
      "<MPD mediaPresentationDuration='PT2.5S'><Period><AdaptationSet "
      "contentType='video'><SegmentTemplate timescale='10' duration='10' "
      "presentationTimeOffset='50' media='parent-$Time$.m4s'/><Representation "
      "bandwidth='1'><SegmentTemplate "
      "media='s-$Time$.m4s'/></Representation></AdaptationSet></Period></MPD>");
  cr_assert_eq(m.video.segment_count, 3);
  cr_assert_eq(m.video.segments[0].time, 50);
  cr_assert_str_eq(m.video.segments[2].url,
                   "https://example.invalid/dir/s-70.m4s");
  dash_manifest_free(&m);
  reject("<MPD mediaPresentationDuration='PT1S'><Period><AdaptationSet "
         "contentType='video'><SegmentTemplate duration='1' eptDelta='-1' "
         "media='x-$Number$'/><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_UNSUPPORTED);
}
Test(dash, additional_xml_and_resource_guards) {
  reject("<MPD xmlns:xlink='http://www.w3.org/1999/xlink'><Period "
         "xlink:href='https://example.invalid/external'/></MPD>",
         DASH_UNSUPPORTED);
  reject("<MPD xml:base='https://example.invalid/'><Period/></MPD>",
         DASH_UNSUPPORTED);
  reject("<MPD><BaseURL>a/</BaseURL><BaseURL>b/</"
         "BaseURL><Period><AdaptationSet contentType='video'><Representation "
         "bandwidth='1'><SegmentList><SegmentURL "
         "media='x'/></SegmentList></Representation></AdaptationSet></Period></"
         "MPD>",
         DASH_INVALID);
  reject("<MPD><Period><AdaptationSet contentType='video'><SegmentTemplate "
         "media='$Number%099d$'><SegmentTimeline><S "
         "d='1'/></SegmentTimeline></SegmentTemplate><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_LIMIT);
  reject("<MPD><Period><AdaptationSet contentType='video'><SegmentTemplate "
         "media='$Number$'><SegmentTimeline><S d='1' "
         "r='4096'/></SegmentTimeline></SegmentTemplate><Representation "
         "bandwidth='1'/></AdaptationSet></Period></MPD>",
         DASH_LIMIT);
  char invalid[] = {'<', 'M', 'P', 'D', '>', (char)0xff, '<',
                    '/', 'M', 'P', 'D', '>', 0};
  reject(invalid, DASH_INVALID);
}

Test(dash, explicit_video_audio_and_stale_selection) {
  const char *xml =
      "<MPD mediaPresentationDuration='PT5S'><Period>"
      "<AdaptationSet mimeType='video/mp4'><SegmentTemplate timescale='1' "
      "duration='1' initialization='$RepresentationID$/init' "
      "media='$RepresentationID$/segment-$Number$'/><Representation id='low' "
      "bandwidth='10' width='640' height='360'/><Representation id='high' "
      "bandwidth='20' width='1280' height='720'/></AdaptationSet>"
      "<AdaptationSet contentType='audio'><Representation id='audio' "
      "bandwidth='5'><SegmentList timescale='1' duration='1'>"
      "<SegmentURL media='audio.m4s'/></SegmentList></Representation>"
      "</AdaptationSet></Period></MPD>";
  DashManifest m = {0};
  char error[128];
  cr_assert_eq(dash_parse_selected(xml, strlen(xml),
                                   "https://example.invalid/main.mpd",
                                   "v0.10|a0", &m, error, sizeof(error)),
               DASH_OK, "%s", error);
  cr_assert_eq(m.video_catalog_count, 2);
  cr_assert_eq(m.audio_catalog_count, 1);
  cr_assert_str_eq(m.video.representation_id, "low");
  cr_assert_eq(m.video_catalog[0].height, 360);
  cr_assert_str_eq(m.audio.representation_id, "audio");
  cr_assert_str_eq(m.selection, "v0.10|a0");
  dash_manifest_free(&m);
  cr_assert_eq(dash_parse_selected(xml, strlen(xml),
                                   "https://example.invalid/main.mpd",
                                   "v0.11|a0", &m, error, sizeof(error)),
               DASH_INVALID);
  cr_assert_null(m.video.segments);
  cr_assert_null(m.audio.segments);
  cr_assert_eq(dash_parse_selected(xml, strlen(xml),
                                   "https://example.invalid/main.mpd", "s0",
                                   &m, error, sizeof(error)),
               DASH_UNSUPPORTED);
}

Test(dash, parses_dynamic_window_with_period_updates) {
  DashManifest m = parse_ok("<MPD type='dynamic' minimumUpdatePeriod='PT0.25S'>"
      "<Period start='PT4S'><AdaptationSet contentType='video'><Representation bandwidth='1'>"
      "<SegmentList startNumber='5'><SegmentURL media='5.mp4'/></SegmentList>"
      "</Representation></AdaptationSet></Period></MPD>");
  cr_assert_eq(m.video.segments[0].number, 5);
  dash_manifest_free(&m);
}

Test(dash, parses_successive_periods_with_local_segment_numbering) {
  DashManifest m = parse_ok("<MPD mediaPresentationDuration='PT4S'>"
      "<Period duration='PT2S'><AdaptationSet contentType='video'><Representation bandwidth='1'>"
      "<SegmentTemplate media='a-$Number$.m4s' duration='1'/></Representation></AdaptationSet></Period>"
      "<Period start='PT2S'><AdaptationSet contentType='video'><Representation bandwidth='1'>"
      "<SegmentTemplate media='b-$Number$.m4s' duration='1'/></Representation></AdaptationSet></Period></MPD>");
  cr_assert_eq(m.video.segment_count, 2);
  dash_manifest_free(&m);
}
