// SPDX-License-Identifier: MIT
#include "youtube_transfer.h"
#include "youtube_sabr.h"
#include <string.h>

bool youtube_response_open(YoutubeResponseFile *response, const char *destination) {
  if (!response) return false;
  *response = (YoutubeResponseFile){0};
  response->file = file_open_scratch(destination);
  return response->file != NULL;
}

bool youtube_response_append(YoutubeResponseFile *response, const void *data,
                              size_t length) {
  const size_t limit = 1024u * 1024u * 1024u;
  if (!response || !response->file || response->data || !data ||
      response->length > limit || length > limit - response->length)
    return false;
  if (fwrite(data, 1, length, response->file) != length) return false;
  response->length += length;
  const unsigned char *bytes = data;
  for (size_t offset = 0; offset < length && !response->invalid_prefix;) {
    if (!response->remaining) {
      if (response->prefix_length == sizeof(response->prefix)) {
        response->invalid_prefix = true;
        break;
      }
      response->prefix[response->prefix_length++] = bytes[offset++];
      size_t consumed = 0;
      int rc = sabr_read_part_prefix(response->prefix, response->prefix_length,
          &consumed, &response->part_type, &response->remaining);
      if (rc < 0) response->invalid_prefix = true;
      if (rc != 1) continue;
      response->prefix_length = 0;
      response->skip_media_id = response->part_type == 21;
    } else {
      size_t count = length - offset;
      if (count > response->remaining) count = response->remaining;
      if (response->part_type == 21) {
        response->media_bytes += count - (response->skip_media_id ? 1 : 0);
        response->skip_media_id = false;
      }
      response->remaining -= (uint32_t)count;
      offset += count;
    }
  }
  return true;
}

bool youtube_response_map(YoutubeResponseFile *response) {
  if (!response || !response->file || !response->length || response->data)
    return false;
  response->data = file_map_readonly(response->file, response->length);
  return response->data != NULL;
}

void youtube_response_close(YoutubeResponseFile *response) {
  if (!response) return;
  if (response->data) file_unmap_readonly(response->data, response->length);
  if (response->file) fclose(response->file);
  *response = (YoutubeResponseFile){0};
}

typedef struct {
  YoutubeTrackState *track;
  uint64_t expected, received, end_ms;
  uint32_t segment;
  bool active, skip, initialization;
} Pending;

size_t youtube_buffered_ranges(const YoutubeTrackState *video, const YoutubeTrackState *audio,
                               const SabrFormatId formats[2], SabrBufferedRange ranges[2]) {
  const YoutubeTrackState *tracks[] = {video, audio};
  size_t count = 0;
  for (size_t i = 0; i < 2; ++i)
    if (tracks[i]->has_segment)
      ranges[count++] = (SabrBufferedRange){
          .format = formats[i], .end_ms = tracks[i]->end_ms,
          .start_segment = tracks[i]->first_segment, .end_segment = tracks[i]->last_segment};
  return count;
}

static long double track_estimated_size(const YoutubeTrackState *track) {
  if (!track->has_end || !track->has_segment || !track->bytes ||
      track->last_segment < track->first_segment ||
      track->end_segment < track->last_segment) return 0;
  uint64_t received = (uint64_t)track->last_segment - track->first_segment + 1;
  uint64_t total = (uint64_t)track->end_segment - track->first_segment + 1;
  return (long double)track->bytes * total / received;
}

uint64_t youtube_estimate_total_size(const YoutubeTrackState *video,
                                     const YoutubeTrackState *audio) {
  long double video_size = track_estimated_size(video);
  long double audio_size = track_estimated_size(audio);
  long double total = video_size + audio_size;
  return video_size > 0 && audio_size > 0 && total < (long double)UINT64_MAX
             ? (uint64_t)total : 0;
}

bool youtube_process_ump_ex(const unsigned char *data, size_t length,
                         const char *video_id, YoutubeTrackState *video,
                         YoutubeTrackState *audio, const char **error) {
  if (error) *error = "Invalid YouTube media response";
  if (!data || !video_id || !video || !audio ||
      video->file == INVALID_FILE_HANDLE || audio->file == INVALID_FILE_HANDLE ||
      video->file == audio->file || video->itag == audio->itag ||
      !video->itag || !audio->itag) return false;
  uint64_t video_start, audio_start;
  if (!file_handle_size(video->file, &video_start) ||
      !file_handle_size(audio->file, &audio_start) ||
      video_start > INT64_MAX || audio_start > INT64_MAX) {
    if (error) *error = "Cannot read YouTube track offsets";
    return false;
  }
  uint64_t video_offset = video_start, audio_offset = audio_start;
  YoutubeTrackState saved_video, saved_audio;
  memcpy(&saved_video, video, sizeof(saved_video));
  memcpy(&saved_audio, audio, sizeof(saved_audio));
  Pending pending[256] = {0};
  Pending *video_writer = NULL, *audio_writer = NULL;
  bool valid = true;
  for (size_t offset = 0; valid && offset < length;) {
    SabrPart part;
    if (sabr_read_part(data, length, &offset, &part) != 1) {
      if (error) *error = "Truncated or oversized YouTube media frame";
      valid = false;
      break;
    }
    if (part.type == 44 || part.type == 46 || part.type == 43) {
      if (error) *error = "YouTube requested fresh playback context; play the video and offer it again";
      valid = false; // server error, reload, or redirect needs a fresh player response
    } else if (part.type == 42) {
      SabrFormatMetadata metadata;
      if (!sabr_decode_format_metadata(part.data, part.length, &metadata) ||
          strcmp(metadata.video_id, video_id) != 0) {
        if (error) *error = "YouTube format metadata does not match the selected video";
        valid = false; break;
      }
      YoutubeTrackState *track = metadata.itag == video->itag ? video :
                                 metadata.itag == audio->itag ? audio : NULL;
      if (track) {
        if (track->has_end &&
            track->end_segment != metadata.end_segment) valid = false;
        track->end_segment = metadata.end_segment;
        track->has_end = true;
      }
    } else if (part.type == 20) {
      SabrMediaHeader header;
      if (!sabr_decode_media_header(part.data, part.length, &header) ||
          strcmp(header.video_id, video_id) != 0 ||
          header.header_id > 255 ||
          pending[header.header_id].active) {
        if (error) *error = "Unsupported YouTube segment header";
        valid = false; break;
      }
      YoutubeTrackState *track = header.itag == video->itag ? video :
                                 header.itag == audio->itag ? audio : NULL;
      if (!track || (!header.is_initialization &&
                     (!header.end_ms ||
                      (track->has_segment ?
                       (uint64_t)header.segment_number > (uint64_t)track->last_segment + 1 :
                       header.segment_number > 1)))) {
        if (error) *error = "YouTube returned an unexpected track or segment gap";
        valid = false; break;
      }
      Pending *p = &pending[header.header_id];
      *p = (Pending){
          .track = track, .expected = header.segment_length,
          .end_ms = header.end_ms, .segment = header.segment_number,
          .active = true, .initialization = header.is_initialization,
          .skip = header.is_initialization ? track->initialized :
                  track->has_segment && header.segment_number <= track->last_segment};
      if (!p->skip) {
        Pending **writer = track == video ? &video_writer : &audio_writer;
        if (*writer) {
          if (error) *error = "YouTube returned overlapping segments for one track";
          valid = false;
          break;
        }
        *writer = p;
      }
    } else if (part.type == 21) {
      if (part.length < 1) { valid = false; break; }
      Pending *p = &pending[part.data[0]];
      size_t chunk = part.length - 1;
      uint64_t *position = p->track == video ? &video_offset : &audio_offset;
      if (!p->active || (p->expected && chunk > p->expected - p->received) ||
          (!p->skip && (chunk > INT64_MAX - *position ||
           (chunk && file_pwrite(p->track->file, part.data + 1, chunk, *position) != 0)))) {
        if (error) *error = "YouTube segment payload is invalid or cannot be written";
        valid = false; break;
      }
      if (!p->skip) *position += chunk;
      p->received += chunk;
    } else if (part.type == 22) {
      if (part.length != 1) { valid = false; break; }
      Pending *p = &pending[part.data[0]];
      if (!p->active || !p->received ||
          (p->expected && p->received != p->expected)) {
        if (error) *error = "YouTube segment ended before its expected size";
        valid = false; break;
      }
      if (!p->skip) {
        if (p->received > UINT64_MAX - p->track->bytes) {
          valid = false;
          break;
        }
        p->track->bytes += p->received;
        if (p->track == video) video_writer = NULL;
        else audio_writer = NULL;
        if (p->initialization) p->track->initialized = true;
        else {
          if (!p->track->has_segment) p->track->first_segment = p->segment;
          p->track->has_segment = true;
          p->track->last_segment = p->segment;
          p->track->end_ms = p->end_ms;
        }
      }
      p->active = false;
    }
  }
  for (size_t i = 0; valid && i < 256; i++)
    if (pending[i].active) {
      if (error) *error = "YouTube response ended with an incomplete segment";
      valid = false;
    }
  if (!valid) {
    bool video_restored = file_handle_resize(video->file, video_start);
    bool audio_restored = file_handle_resize(audio->file, audio_start);
    memcpy(video, &saved_video, sizeof(*video));
    memcpy(audio, &saved_audio, sizeof(*audio));
    if ((!video_restored || !audio_restored) && error)
      *error = "Cannot roll back YouTube track files";
  }
  return valid;
}

bool youtube_process_ump(const unsigned char *data, size_t length,
                         const char *video_id, YoutubeTrackState *video,
                         YoutubeTrackState *audio) {
  return youtube_process_ump_ex(data, length, video_id, video, audio, NULL);
}
