// SPDX-License-Identifier: MIT
#include "../src/engine/youtube_sabr.h"
#include "../src/engine/youtube_download.h"
#include "../src/engine/youtube_transfer.h"
#include <criterion/criterion.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef CDM_TEST_SABR_TRANSFER
#include "../src/core/queue_manager.h"
#include "../src/engine/engine_runner.h"
#include "../src/persistence/db.h"
#include "../src/platform/ipc_socket.h"
#include <curl/curl.h>
#include <openssl/evp.h>
#include <stdarg.h>
#endif

static bool contains_bytes(const unsigned char *haystack, size_t length,
                           const unsigned char *needle, size_t needle_length) {
  for (size_t i = 0; i + needle_length <= length; i++)
    if (memcmp(haystack + i, needle, needle_length) == 0) return true;
  return false;
}

Test(youtube_sabr, parses_ump_framing_and_rejects_partial_parts) {
  const unsigned char frames[] = {51, 0xac, 0xbb, 0x0a, 0x08};
  size_t offset = 0;
  SabrPart part = {0};
  cr_assert_eq(sabr_read_part(frames, sizeof(frames), &offset, &part), 0);
  cr_assert_eq(offset, 0, "partial UMP part must remain buffered");
  const unsigned char complete[] = {20, 3, 0x08, 0x07, 0x18, 22, 1, 7};
  cr_assert_eq(sabr_read_part(complete, sizeof(complete), &offset, &part), 1);
  cr_assert_eq(part.type, 20);
  cr_assert_eq(part.length, 3);
  cr_assert_eq(offset, 5);
  cr_assert_eq(sabr_read_part(complete, sizeof(complete), &offset, &part), 1);
  cr_assert_eq(part.type, 22);
  cr_assert_eq(offset, sizeof(complete));
}

Test(youtube_sabr, reports_stream_protection_before_transferring_media) {
  const unsigned char accepted[] = {58, 2, 8, 1};
  const unsigned char pending[] = {58, 2, 8, 2};
  const unsigned char rejected[] = {58, 2, 8, 3};
  const unsigned char malformed[] = {58, 2, 8};
  cr_assert_eq(sabr_protection_status(accepted, sizeof(accepted)), 1);
  cr_assert_eq(sabr_protection_status(pending, sizeof(pending)), 2);
  cr_assert_eq(sabr_protection_status(rejected, sizeof(rejected)), 3);
  cr_assert_eq(sabr_protection_status(malformed, sizeof(malformed)), -1);
}

Test(youtube_sabr, decodes_bounded_media_header) {
  const unsigned char data[] = {0x08, 0x05, 0x12, 0x0b,
      'f','i','x','t','u','r','e','1','2','3','4',
      0x18, 0xa0, 0x01, 0x40, 0x01, 0x48, 0x02,
      0x58, 0xe8, 0x07, 0x60, 0xd0, 0x0f, 0x70, 0x64};
  SabrMediaHeader header = {0};
  cr_assert(sabr_decode_media_header(data, sizeof(data), &header));
  cr_assert_eq(header.header_id, 5);
  cr_assert_eq(header.itag, 160);
  cr_assert(header.is_initialization);
  cr_assert_eq(header.segment_number, 2);
  cr_assert_eq(header.start_ms, 1000);
  cr_assert_eq(header.duration_ms, 2000);
  cr_assert_eq(header.end_ms, 3000, "millisecond timing is a valid alternative to time_range");
  cr_assert_eq(header.segment_length, 100);
  cr_assert_str_eq(header.video_id, "fixture1234");
  cr_assert(!sabr_decode_media_header(data, 14, &header));
  const unsigned char nested[] = {0x08, 0x05, 0x12, 0x0b,
      'f','i','x','t','u','r','e','1','2','3','4',
      0x6a, 3, 8, 0xa0, 1, 0x60, 0xe8, 7};
  cr_assert(sabr_decode_media_header(nested, sizeof(nested), &header));
  cr_assert_eq(header.itag, 160);
  cr_assert_eq(header.end_ms, 1000);
  cr_assert(sabr_decode_media_header(nested + 2, sizeof(nested) - 2, &header));
  cr_assert_eq(header.header_id, 0, "omitted optional header_id defaults to zero");
}

Test(youtube_sabr, stores_large_response_without_a_heap_sized_download_buffer) {
  YoutubeResponseFile response = {0};
  char directory[] = "/tmp/cdm-youtube-response-XXXXXX";
  cr_assert_not_null(mkdtemp(directory));
  char destination[128];
  snprintf(destination, sizeof(destination), "%s/video.mp4", directory);
  cr_assert(youtube_response_open(&response, destination));
  cr_assert_eq(rmdir(directory), 0, "spool must already be unlinked");
  unsigned char chunk[65536];
  memset(chunk, 0x5a, sizeof(chunk));
  for (int i = 0; i < 300; i++)
    cr_assert(youtube_response_append(&response, chunk, sizeof(chunk)));
  cr_assert_eq(response.length, 300 * sizeof(chunk));
  cr_assert(youtube_response_map(&response));
  cr_assert_eq(response.data[0], 0x5a);
  cr_assert_eq(response.data[response.length - 1], 0x5a);
  youtube_response_close(&response);
  cr_assert_null(response.file);
  cr_assert_null(response.data);
}

Test(youtube_sabr, builds_selected_video_audio_request_without_overflow) {
  const unsigned char config[] = {0x01, 0x02, 0x03};
  unsigned char output[256];
  size_t length = 0;
  SabrFormatId video = {.itag = 401, .last_modified = 1700000000000000ULL,
                        .xtags = "vtag"};
  SabrFormatId audio = {.itag = 140, .last_modified = 1700000000000001ULL,
                        .xtags = "atag"};
  cr_assert(sabr_encode_request(&video, &audio, 2160, 0, config,
                                sizeof(config), output, sizeof(output), &length));
  cr_assert_gt(length, 20);
  cr_assert_lt(length, sizeof(output));
  cr_assert_eq(output[0], 0x0a, "field 1 is ClientAbrState");
  cr_assert(contains_bytes(output, length, config, sizeof(config)));
  cr_assert(contains_bytes(output, length, (const unsigned char *)"vtag", 4));
  cr_assert(contains_bytes(output, length, (const unsigned char *)"atag", 4));
  cr_assert(!sabr_encode_request(&video, &audio, 2160, 0, config,
                                 sizeof(config), output, 8, &length));
}

Test(youtube_sabr, sends_completed_ranges_for_both_tracks) {
  const SabrFormatId video = {.itag = 160, .last_modified = 123};
  const SabrFormatId audio = {.itag = 140, .last_modified = 456};
  const SabrBufferedRange ranges[] = {
      {.format = video, .end_ms = 11261, .end_segment = 2},
      {.format = audio, .end_ms = 9985, .end_segment = 1}};
  unsigned char output[512];
  size_t length = 0;
  cr_assert(sabr_encode_request_with_ranges(&video, &audio, 144, 9985,
      (const unsigned char *)"cfg", 3, ranges, 2, output,
      sizeof(output), &length));
  cr_assert_gt(length, 50);
  cr_assert(!sabr_encode_request_with_ranges(&video, &audio, 144, 9985,
      (const unsigned char *)"cfg", 3, ranges, 3, output,
      sizeof(output), &length));
}

Test(youtube_sabr, captures_bounded_browser_request_and_reuses_its_context) {
  unsigned char body[128] = {0x2a, 0x03, 1, 2, 3,
      0x8a, 0x01, 0x03, 0x08, 0x91, 0x03,
      0x82, 0x01, 0x03, 0x08, 0x8c, 0x01,
      0x9a, 0x01, 34, 0x12, 32};
  memset(body + 22, 0x5a, 32);
  SabrCapturedRequest captured = {0};
  cr_assert(sabr_parse_captured_request(body, 54, 401, &captured));
  cr_assert_eq(captured.config_length, 3);
  cr_assert_eq(captured.context_length, 34);
  cr_assert_eq(captured.video_format_length, 3);
  cr_assert_eq(captured.audio_format_length, 3);
  cr_assert_eq(captured.audio_itag, 140);
  SabrFormatId video = {.itag = 401, .raw = captured.video_format,
                        .raw_length = captured.video_format_length};
  SabrFormatId audio = {.itag = 140, .raw = captured.audio_format,
                        .raw_length = captured.audio_format_length};
  unsigned char request[256]; size_t length = 0;
  cr_assert(sabr_encode_request_with_context(&video, &audio, 2160, 0,
      captured.config, captured.config_length, NULL, 0,
      captured.context, captured.context_length,
      request, sizeof(request), &length));
  cr_assert(contains_bytes(request, length,
      captured.context, captured.context_length));
  const unsigned char policy[] = {35, 5, 0x3a, 3, 'a', 'b', 'c'};
  cr_assert(sabr_update_playback_context(&captured, policy, sizeof(policy)));
  const unsigned char cookie[] = {0x1a, 3, 'a', 'b', 'c'};
  cr_assert(contains_bytes(captured.context, captured.context_length,
                           cookie, sizeof(cookie)));
  cr_assert(sabr_parse_captured_request(body, 54, 400, &captured));
  cr_assert_eq(captured.video_format_length, 0);
  cr_assert(!sabr_parse_captured_request(body, 53, 401, &captured));
  body[15] = 0xfb; // Web playback may offer Opus 251 instead of AAC 140.
  cr_assert(sabr_parse_captured_request(body, 54, 401, &captured));
  cr_assert_eq(captured.audio_itag, 251);
  // Other offered formats can contain fields we do not need to decode.
  const unsigned char unknown_format[] = {0x8a, 0x01, 0x05,
      0x0d, 1, 2, 3, 4};
  memcpy(body + 54, unknown_format, sizeof(unknown_format));
  cr_assert(sabr_parse_captured_request(body, 54 + sizeof(unknown_format),
                                        401, &captured));
  unsigned char audio_only[54];
  memcpy(audio_only, body, 54);
  memmove(audio_only + 5, audio_only + 11, 43);
  cr_assert(sabr_parse_captured_request(audio_only, 48, 401, &captured));
  cr_assert_eq(captured.video_format_length, 0);
  cr_assert_eq(captured.audio_itag, 251);
  body[21] = 10;
  cr_assert(!sabr_parse_captured_request(body, 54, 401, &captured));
}

Test(youtube_sabr, reads_track_end_and_segment_time_range) {
  const unsigned char metadata[] = {
      0x0a, 0x0b, 'f','i','x','t','u','r','e','1','2','3','4',
      0x12, 0x03, 0x08, 0xa0, 0x01, 0x20, 0x58};
  SabrFormatMetadata parsed = {0};
  cr_assert(sabr_decode_format_metadata(metadata, sizeof(metadata), &parsed));
  cr_assert_eq(parsed.itag, 160);
  cr_assert_eq(parsed.end_segment, 88);
  cr_assert_str_eq(parsed.video_id, "fixture1234");
  const unsigned char header[] = {
      0x08, 0x03, 0x12, 0x0b, 'f','i','x','t','u','r','e','1','2','3','4',
      0x18, 0xa0, 0x01, 0x48, 0x02,
      0x7a, 0x0c, 0x08, 0x8f, 0xa0, 0x08, 0x10, 0xdf, 0x9f, 0x08,
      0x18, 0xc0, 0xbb, 0x01};
  SabrMediaHeader segment = {0};
  cr_assert(sabr_decode_media_header(header, sizeof(header), &segment));
  cr_assert_gt(segment.end_ms, 0);
}

Test(youtube_sabr, selects_advertised_video_and_audio_from_player) {
  const char *json = "{\"playabilityStatus\":{\"status\":\"OK\"},"
      "\"videoDetails\":{\"videoId\":\"fixture1234\",\"isLive\":false},"
      "\"streamingData\":{\"serverAbrStreamingUrl\":"
      "\"https://r.example.invalid/videoplayback\",\"adaptiveFormats\":["
      "{\"itag\":401,\"mimeType\":\"video/mp4; codecs=av01\","
      "\"height\":2160,\"lastModified\":\"123456\",\"contentLength\":\"1000\"},"
      "{\"itag\":140,\"mimeType\":\"audio/mp4; codecs=mp4a\","
      "\"lastModified\":\"123457\",\"contentLength\":\"100\"}]},"
      "\"playerConfig\":{\"mediaCommonConfig\":{\"mediaUstreamerRequestConfig\":{"
      "\"videoPlaybackUstreamerConfig\":\"AQID-_8\"}}}}";
  YoutubeSelection selected = {0};
  cr_assert(youtube_parse_player(json, "fixture1234", 401, &selected));
  cr_assert_eq(selected.video_itag, 401);
  cr_assert_eq(selected.audio_itag, 140);
  cr_assert_eq(selected.height, 2160);
  cr_assert_eq(selected.expected_size, 1100);
  cr_assert_eq(selected.config_length, 5);
  cr_assert_eq(selected.config[3], 0xfb);
  cr_assert(!youtube_parse_player(json, "wrong1234", 401, &selected));
  cr_assert(!youtube_parse_player(json, "fixture1234", 400, &selected));
}

Test(youtube_sabr, estimates_combined_bytes_from_each_tracks_segment_count) {
  YoutubeTrackState video = {.first_segment = 1, .last_segment = 2,
      .end_segment = 10, .bytes = 1200, .has_segment = true, .has_end = true};
  YoutubeTrackState audio = {.first_segment = 0, .last_segment = 3,
      .end_segment = 7, .bytes = 400, .has_segment = true, .has_end = true};
  cr_assert_eq(youtube_estimate_total_size(&video, &audio), 6800);
  audio.has_end = false;
  cr_assert_eq(youtube_estimate_total_size(&video, &audio), 0);
  audio.has_end = true;
  audio.last_segment = audio.end_segment;
  audio.bytes = 700;
  cr_assert_eq(youtube_estimate_total_size(&video, &audio), 6700);
}

Test(youtube_sabr, replaces_browser_request_sequence_without_duplicate_parameter) {
  char url[128];
  cr_assert(youtube_sequence_url("https://r.googlevideo.com/videoplayback?rn=7&x=1",
                                 8, url, sizeof(url)));
  cr_assert_str_eq(url, "https://r.googlevideo.com/videoplayback?rn=8&x=1");
  cr_assert(youtube_sequence_url("https://r.googlevideo.com/videoplayback?x=1",
                                 0, url, sizeof(url)));
  cr_assert_str_eq(url, "https://r.googlevideo.com/videoplayback?x=1&rn=0");
  cr_assert(!youtube_sequence_url("https://r.googlevideo.com/videoplayback",
                                  1, url, 8));
}

static void append_part(unsigned char *out, size_t *length, unsigned char kind,
                        const unsigned char *payload, size_t payload_length) {
  cr_assert_lt(payload_length, 128);
  out[(*length)++] = kind;
  out[(*length)++] = (unsigned char)payload_length;
  memcpy(out + *length, payload, payload_length);
  *length += payload_length;
}

Test(youtube_sabr, writes_ordered_tracks_and_rolls_back_bad_response) {
  FILE *video_file = tmpfile(), *audio_file = tmpfile();
  cr_assert_not_null(video_file);
  cr_assert_not_null(audio_file);
  YoutubeTrackState video = {.file = fileno(video_file), .itag = 160,
                             .end_segment = 1};
  YoutubeTrackState audio = {.file = fileno(audio_file), .itag = 140,
                             .end_segment = 1};
  const unsigned char vh[] = {0x08,0x03,0x12,0x0b,
      'f','i','x','t','u','r','e','1','2','3','4',
      0x18,0xa0,0x01,0x48,0x01,0x70,0x03,
      0x7a,0x08,0x08,0x00,0x10,0xe8,0x07,0x18,0xe8,0x07};
  const unsigned char ah[] = {0x08,0x04,0x12,0x0b,
      'f','i','x','t','u','r','e','1','2','3','4',
      0x18,0x8c,0x01,0x48,0x01,0x70,0x03,
      0x7a,0x08,0x08,0x00,0x10,0xe8,0x07,0x18,0xe8,0x07};
  unsigned char data[256]; size_t length = 0;
  const unsigned char video_chunk[] = {3,'v','i','d'};
  const unsigned char audio_chunk[] = {4,'a','u','d'};
  const unsigned char bad_chunk[] = {3,'b','a','d'};
  append_part(data, &length, 20, vh, sizeof(vh));
  append_part(data, &length, 21, video_chunk, sizeof(video_chunk));
  append_part(data, &length, 22, (const unsigned char *)"\x03", 1);
  append_part(data, &length, 20, ah, sizeof(ah));
  append_part(data, &length, 21, audio_chunk, sizeof(audio_chunk));
  append_part(data, &length, 22, (const unsigned char *)"\x04", 1);
  cr_assert(youtube_process_ump(data, length, "fixture1234", &video, &audio));
  cr_assert_eq(video.last_segment, 1);
  cr_assert_eq(audio.last_segment, 1);
  cr_assert_eq(video.bytes, 3);
  cr_assert_eq(audio.bytes, 3);
  cr_assert_eq(video.end_ms, 1000);
  // Some streams number the first media segment zero.
  unsigned char zero_header[sizeof(vh)];
  memcpy(zero_header, vh, sizeof(vh));
  zero_header[19] = 0;
  FILE *zero_file = tmpfile();
  cr_assert_not_null(zero_file);
  YoutubeTrackState zero_video = {.file = fileno(zero_file), .itag = 160};
  unsigned char zero_data[128]; size_t zero_length = 0;
  append_part(zero_data, &zero_length, 20, zero_header, sizeof(zero_header));
  append_part(zero_data, &zero_length, 21, video_chunk, sizeof(video_chunk));
  append_part(zero_data, &zero_length, 22, (const unsigned char *)"\x03", 1);
  cr_assert(youtube_process_ump(zero_data, zero_length, "fixture1234",
                                &zero_video, &audio));
  cr_assert_eq(zero_video.bytes, 3);
  fclose(zero_file);
  // segment_length_bytes is optional; MEDIA_END delimits an unsized segment.
  unsigned char unsized_header[sizeof(vh) - 2];
  memcpy(unsized_header, vh, 20);
  memcpy(unsized_header + 20, vh + 22, sizeof(vh) - 22);
  FILE *unsized_file = tmpfile();
  cr_assert_not_null(unsized_file);
  YoutubeTrackState unsized_video = {.file = fileno(unsized_file), .itag = 160};
  zero_length = 0;
  append_part(zero_data, &zero_length, 20, unsized_header, sizeof(unsized_header));
  append_part(zero_data, &zero_length, 21, video_chunk, sizeof(video_chunk));
  append_part(zero_data, &zero_length, 22, (const unsigned char *)"\x03", 1);
  cr_assert(youtube_process_ump(zero_data, zero_length, "fixture1234",
                                &unsized_video, &audio));
  cr_assert_eq(unsized_video.bytes, 3);
  fclose(unsized_file);
  append_part(data, &length, 21, bad_chunk, sizeof(bad_chunk));
  cr_assert(!youtube_process_ump(data, length, "fixture1234", &video, &audio));
  cr_assert_eq(video.bytes, 3);
  cr_assert_eq(lseek(video.file, 0, SEEK_END), 3);
  cr_assert_eq(lseek(audio.file, 0, SEEK_END), 3);
  /* A fresh session acknowledges the saved range and can replay its final
   * segment while delivering the next one. Only the new bytes are appended. */
  length = 0;
  append_part(data, &length, 20, vh, sizeof(vh));
  append_part(data, &length, 21, video_chunk, sizeof(video_chunk));
  append_part(data, &length, 22, (const unsigned char *)"\x03", 1);
  unsigned char next_header[sizeof(vh)];
  memcpy(next_header, vh, sizeof(vh));
  next_header[19] = 2;
  append_part(data, &length, 20, next_header, sizeof(next_header));
  append_part(data, &length, 21, bad_chunk, sizeof(bad_chunk));
  append_part(data, &length, 22, (const unsigned char *)"\x03", 1);
  cr_assert(youtube_process_ump(data, length, "fixture1234", &video, &audio));
  cr_assert_eq(video.last_segment, 2);
  cr_assert_eq(video.bytes, 6);
  rewind(video_file);
  char saved[6];
  cr_assert_eq(fread(saved, 1, sizeof(saved), video_file), sizeof(saved));
  cr_assert_arr_eq(saved, "vidbad", sizeof(saved));
  fclose(video_file);
  fclose(audio_file);
}

Test(youtube_sabr, consumes_media_frames_larger_than_old_response_limit) {
  YoutubeResponseFile response = {0};
  cr_assert(youtube_response_open(&response, NULL));
  // Twenty MiB in one UMP MEDIA part, no declared segment size.
  const unsigned char header[] = {0x08,3,0x12,11,
      'f','i','x','t','u','r','e','1','2','3','4',
      0x18,0xa0,1,0x48,1,0x60,0xe8,7};
  unsigned char prefix[64]; size_t prefix_length = 0;
  append_part(prefix, &prefix_length, 20, header, sizeof(header));
  cr_assert(youtube_response_append(&response, prefix, prefix_length));
  const unsigned char media[] = {21,0xf0,1,0,0x40,1,3}; // size=20MiB+1
  for (size_t i = 0; i < sizeof(media); i++)
    cr_assert(youtube_response_append(&response, media + i, 1));
  unsigned char data[65536]; memset(data, 'v', sizeof(data));
  for (int i = 0; i < 320; i++)
    cr_assert(youtube_response_append(&response, data, sizeof(data)));
  const unsigned char end[] = {22,1,3};
  cr_assert(youtube_response_append(&response, end, sizeof(end)));
  cr_assert(youtube_response_map(&response));
  FILE *vf = tmpfile(), *af = tmpfile();
  cr_assert(vf && af);
  YoutubeTrackState video = {.file=fileno(vf), .itag=160};
  YoutubeTrackState audio = {.file=fileno(af), .itag=140};
  cr_assert(youtube_process_ump(response.data, response.length, "fixture1234",
                                &video, &audio));
  cr_assert_eq(video.bytes, 20u * 1024 * 1024);
  cr_assert_eq(lseek(video.file, 0, SEEK_END), video.bytes);
  fclose(vf); fclose(af);
  youtube_response_close(&response);
}

Test(youtube_sabr, reload_keeps_complete_segments_and_resumes_without_duplicates) {
  FILE *vf = tmpfile(), *af = tmpfile();
  cr_assert(vf && af);
  YoutubeTrackState video = {.file = fileno(vf), .itag = 160};
  YoutubeTrackState audio = {.file = fileno(af), .itag = 140};
  const size_t media_size = 3u * 1024 * 1024;
  unsigned char *data = malloc(media_size + 128);
  cr_assert_not_null(data);
  unsigned char header[] = {8,3,18,11,'f','i','x','t','u','r','e','1','2','3','4',
      24,160,1,72,1,96,232,7};
  size_t length = 0;
  append_part(data, &length, 20, header, sizeof(header));
  const unsigned char media_prefix[] = {21,0xf0,1,0,0x30,0,3};
  memcpy(data + length, media_prefix, sizeof(media_prefix));
  length += sizeof(media_prefix);
  memset(data + length, 'v', media_size);
  length += media_size;
  append_part(data, &length, 22, (const unsigned char *)"\x03", 1);
  header[19] = 2;
  append_part(data, &length, 20, header, sizeof(header));
  const unsigned char next_media[] = {3, 'n'};
  append_part(data, &length, 21, next_media, sizeof(next_media));
  size_t second_segment = length;
  data[length++] = 46;
  data[length++] = 0;

  const char *error = NULL;
  uint32_t context_part = 0;
  cr_assert(!youtube_process_ump_ex(data, length, "fixture1234", &video, &audio, &error, &context_part));
  cr_assert(strstr(error, "fresh playback context"));
  cr_assert_eq(context_part, 46);
  cr_assert_eq(video.bytes, media_size, "preserve the completed segment on reload");
  cr_assert_eq(lseek(video.file, 0, SEEK_END), media_size,
               "remove the incomplete second segment");
  const SabrFormatId formats[] = {{.itag = 160}, {.itag = 140}};
  SabrBufferedRange ranges[2];
  cr_assert_eq(youtube_buffered_ranges(&video, &audio, formats, ranges), 1);
  cr_assert_eq(ranges[0].end_segment, 1);
  cr_assert_eq(ranges[0].end_ms, 1000);

  /* The refreshed session replays segment 1 and delivers a complete segment 2. */
  length = second_segment;
  append_part(data, &length, 22, (const unsigned char *)"\x03", 1);
  cr_assert(youtube_process_ump(data, length, "fixture1234", &video, &audio));
  cr_assert_eq(video.last_segment, 2);
  cr_assert_eq(video.bytes, media_size + 1);
  cr_assert_eq(lseek(video.file, 0, SEEK_END), media_size + 1);
  free(data);
  fclose(vf);
  fclose(af);
}

#ifdef CDM_TEST_SABR_TRANSFER
/* Use real SABR requests, response spooling and checkpoints with a scripted
 * CDN and browser at the two external transport boundaries. */
static struct {
  Download *job;
  unsigned calls, challenges;
  bool refresh_available;
  curl_write_callback write;
  void *write_data;
  const unsigned char *body;
  size_t length;
  char url[2100];
} transfer_fixture;
static const size_t transfer_bytes = 3u * 1024 * 1024;
static const char renewed_url[] = "https://rr2.googlevideo.com/videoplayback?sabr=1";

static void encode_capture(char *encoded, unsigned char config, unsigned char token) {
  unsigned char body[] = {0x2a,1,config,0x82,1,3,8,140,1,0x8a,1,3,8,160,1,
      0x9a,1,39,0x12,32,[52] = 0x1a,3,'n','e','w'};
  memset(body + 20, token, 32);
  EVP_EncodeBlock((unsigned char *)encoded, body, sizeof(body));
}

CURLcode __wrap_curl_easy_setopt(CURL *curl, CURLoption option, ...) {
  (void)curl;
  va_list args;
  va_start(args, option);
  switch (option) {
  case CURLOPT_URL:
    snprintf(transfer_fixture.url, sizeof(transfer_fixture.url), "%s", va_arg(args, const char *));
    break;
  case CURLOPT_POSTFIELDS: transfer_fixture.body = va_arg(args, const void *); break;
  case CURLOPT_POSTFIELDSIZE_LARGE: transfer_fixture.length = (size_t)va_arg(args, curl_off_t); break;
  case CURLOPT_WRITEFUNCTION: transfer_fixture.write = va_arg(args, curl_write_callback); break;
  case CURLOPT_WRITEDATA: transfer_fixture.write_data = va_arg(args, void *); break;
  default: break;
  }
  va_end(args);
  return CURLE_OK;
}

CURLcode __wrap_curl_easy_getinfo(CURL *curl, CURLINFO info, ...) {
  (void)curl;
  cr_assert_eq(info, CURLINFO_RESPONSE_CODE);
  va_list args;
  va_start(args, info);
  *va_arg(args, long *) = 200;
  va_end(args);
  return CURLE_OK;
}

static void send_fixture_bytes(const void *data, size_t size) {
  cr_assert_eq(transfer_fixture.write((char *)data, 1, size, transfer_fixture.write_data), size);
}

CURLcode __wrap_curl_easy_perform(CURL *curl) {
  (void)curl;
  const unsigned char accepted[] = {58,2,8,1};
  unsigned char video_header[] = {8,3,18,11,'f','i','x','t','u','r','e','1','2','3','4',
      24,160,1,72,1,96,232,7};
  unsigned char audio_header[sizeof(video_header)];
  memcpy(audio_header, video_header, sizeof(audio_header));
  audio_header[1] = 4;
  audio_header[16] = 140;
  unsigned char data[160];
  size_t length = 0;
  switch (++transfer_fixture.calls) {
  case 1: {
    cr_assert(strstr(transfer_fixture.url, "rr1.googlevideo.com"));
    send_fixture_bytes(accepted, sizeof(accepted));
    append_part(data, &length, 20, video_header, sizeof(video_header));
    send_fixture_bytes(data, length);
    const unsigned char prefix[] = {21,0xf0,1,0,0x30,0,3};
    send_fixture_bytes(prefix, sizeof(prefix));
    unsigned char block[65536];
    memset(block, 'v', sizeof(block));
    for (size_t i = 0; i < transfer_bytes; i += sizeof(block))
      send_fixture_bytes(block, sizeof(block));
    const unsigned char end[] = {22,1,3};
    send_fixture_bytes(end, sizeof(end));
    break;
  }
  case 2: {
    cr_assert(strstr(transfer_fixture.url, "rn=1"));
    cr_assert_eq(atomic_load(&transfer_fixture.job->bytes_downloaded), transfer_bytes);
    const unsigned char reload[] = {46,0};
    send_fixture_bytes(reload, sizeof(reload));
    break;
  }
  case 3: {
    cr_assert_str_eq(transfer_fixture.url,
        "https://rr2.googlevideo.com/videoplayback?sabr=1&rn=0");
    unsigned char token[32];
    memset(token, 'R', sizeof(token));
    const unsigned char config[] = {0x2a,1,9}, cookie[] = {0x1a,3,'n','e','w'};
    const unsigned char saved_range[] = {0x0a,3,8,160,1,0x10,0,0x18,232,7,0x20,1,0x28,1};
    cr_assert(contains_bytes(transfer_fixture.body, transfer_fixture.length, config, sizeof(config)));
    cr_assert(contains_bytes(transfer_fixture.body, transfer_fixture.length, token, sizeof(token)));
    cr_assert(contains_bytes(transfer_fixture.body, transfer_fixture.length, cookie, sizeof(cookie)));
    cr_assert(contains_bytes(transfer_fixture.body, transfer_fixture.length, saved_range, sizeof(saved_range)));
    send_fixture_bytes(accepted, sizeof(accepted));
    video_header[19] = 2;
    const unsigned char video_meta[] = {10,11,'f','i','x','t','u','r','e','1','2','3','4',
        18,3,8,160,1,32,2};
    const unsigned char audio_meta[] = {10,11,'f','i','x','t','u','r','e','1','2','3','4',
        18,3,8,140,1,32,1};
    append_part(data, &length, 42, video_meta, sizeof(video_meta));
    append_part(data, &length, 42, audio_meta, sizeof(audio_meta));
    append_part(data, &length, 20, video_header, sizeof(video_header));
    append_part(data, &length, 21, (const unsigned char *)"\3v", 2);
    append_part(data, &length, 22, (const unsigned char *)"\3", 1);
    append_part(data, &length, 20, audio_header, sizeof(audio_header));
    append_part(data, &length, 21, (const unsigned char *)"\4a", 2);
    append_part(data, &length, 22, (const unsigned char *)"\4", 1);
    send_fixture_bytes(data, length);
    break;
  }
  default: cr_assert_fail("unexpected extra SABR request");
  }
  return CURLE_OK;
}

bool __wrap_ipc_request_youtube_context(const IpcYoutubeContextChallenge *challenge) {
  cr_assert_eq(challenge->download_id, transfer_fixture.job->id);
  cr_assert_eq(atomic_load(&transfer_fixture.job->bytes_downloaded), transfer_bytes);
  transfer_fixture.challenges++;
  if (transfer_fixture.refresh_available) {
    char encoded[128];
    encode_capture(encoded, 9, 'R');
    youtube_submit_context(challenge->download_id, challenge->challenge + 1, "", "");
    youtube_submit_context(challenge->download_id, challenge->challenge, renewed_url, encoded);
  }
  return transfer_fixture.refresh_available;
}

static void run_reload_transfer(bool refresh_available) {
  char dir[] = "/tmp/cdm-sabr-test-XXXXXX";
  cr_assert_not_null(mkdtemp(dir));
  cr_assert_eq(db_init(":memory:"), 0);
  RequestOptions request = {.browser_context = true, .youtube_height = 1440};
  strcpy(request.youtube_sabr_url, "https://rr1.googlevideo.com/videoplayback?sabr=1");
  encode_capture(request.youtube_request_b64, 1, 'T');
  Download job = {.id = 1, .reserved_file = true, .request = &request,
      .url = "https://www.youtube.com/watch?v=fixture1234", .site_format_id = "160"};
  snprintf(job.dest_path, sizeof(job.dest_path), "%s/video.mp4", dir);
  FILE *reservation = fopen(job.dest_path, "wb");
  cr_assert_not_null(reservation);
  fclose(reservation);
  cr_assert_eq(db_insert_reserved_download(job.id, job.url, job.dest_path, NULL), 0);
  transfer_fixture.job = &job;
  transfer_fixture.refresh_available = refresh_available;

  cr_assert_eq(youtube_run_download(&job), refresh_available ? 0 : ENGINE_YOUTUBE_CONTEXT_REQUIRED);
  cr_assert_eq(transfer_fixture.challenges, 1);
  cr_assert_eq(transfer_fixture.calls, refresh_available ? 3 : 2);
  cr_assert_eq(atomic_load(&job.bytes_downloaded), transfer_bytes + (refresh_available ? 1 : 0));
  if (refresh_available) {
    char companion[1100];
    snprintf(companion, sizeof(companion), "%s.audio.m4a", job.dest_path);
    cr_assert_eq(unlink(companion), 0);
  } else {
    cr_assert_not_null(job.media_checkpoint);
    queue_manager_discard_media_checkpoint(&job);
  }
  cr_assert_eq(unlink(job.dest_path), 0);
  cr_assert_eq(rmdir(dir), 0);
  db_close();
}

Test(youtube_sabr, a_mid_transfer_reload_keeps_progress_when_the_tab_cannot_refresh) {
  run_reload_transfer(false);
}

Test(youtube_sabr, a_mid_transfer_reload_retries_with_the_fresh_capture_and_saved_range) {
  run_reload_transfer(true);
}
#endif

Test(youtube_sabr, checkpoint_identity_ignores_auth_but_requires_identical_track_versions) {
  YoutubeSelection original = {.video_id = "fixture1234", .video_itag = 160,
      .audio_itag = 140, .height = 144, .video_last_modified = 27,
      .audio_last_modified = 42};
  YoutubeSelection fresh = original;
  strcpy(fresh.stream_url, "https://media.example/play?token=rotated");
  fresh.config[0] = 42;
  fresh.config_length = 1;
  char first[65], second[65];
  cr_assert(youtube_selection_identity(&original, first));
  cr_assert(youtube_selection_identity(&fresh, second));
  cr_assert_str_eq(first, second);
  YoutubeTrackState video = {.itag = 160, .has_segment = true, .first_segment = 1,
      .last_segment = 4, .end_ms = 8000, .bytes = 1234};
  YoutubeTrackState audio = {.itag = 140, .has_segment = true, .first_segment = 1,
      .last_segment = 3, .end_ms = 6000, .bytes = 567};
  SabrFormatId formats[2] = {{.itag = 160}, {.itag = 140}};
  SabrBufferedRange ranges[2];
  cr_assert_eq(youtube_buffered_ranges(&video, &audio, formats, ranges), 2);
  cr_assert_eq(ranges[0].end_segment, 4);
  cr_assert_eq(ranges[1].end_segment, 3);
  cr_assert_eq(ranges[1].end_ms, 6000);
  fresh.audio_last_modified++;
  cr_assert(youtube_selection_identity(&fresh, second));
  cr_assert_str_neq(first, second);
  fresh = original;
  fresh.browser_capture.video_format[0] = 7;
  fresh.browser_capture.video_format_length = 1;
  cr_assert(youtube_selection_identity(&fresh, second));
  cr_assert_str_neq(first, second);
}
