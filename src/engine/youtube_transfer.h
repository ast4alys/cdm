// SPDX-License-Identifier: MIT
#ifndef CDM_YOUTUBE_TRANSFER_H
#define CDM_YOUTUBE_TRANSFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "../platform/file_io.h"
#include "youtube_sabr.h"

/* One bounded server response, backed by private temporary storage. */
typedef struct {
  FILE *file;
  const unsigned char *data;
  size_t length;
  uint64_t media_bytes;
  unsigned char prefix[10];
  size_t prefix_length;
  uint32_t part_type, remaining;
  bool skip_media_id, invalid_prefix;
} YoutubeResponseFile;
bool youtube_response_open(YoutubeResponseFile *response, const char *destination);
bool youtube_response_append(YoutubeResponseFile *response, const void *data,
                              size_t length);
bool youtube_response_map(YoutubeResponseFile *response);
void youtube_response_close(YoutubeResponseFile *response);

typedef struct {
  FileHandle file;
  uint32_t itag, first_segment, last_segment, end_segment;
  uint64_t end_ms, bytes;
  bool initialized, has_segment, has_end;
} YoutubeTrackState;

size_t youtube_buffered_ranges(const YoutubeTrackState *video, const YoutubeTrackState *audio,
                               const SabrFormatId formats[2], SabrBufferedRange ranges[2]);

/* Project the combined size from each track's completed and final segment
 * numbers. Returns zero until both tracks have usable samples. */
uint64_t youtube_estimate_total_size(const YoutubeTrackState *video,
                                     const YoutubeTrackState *audio);

/* Append only complete, ordered media segments. On malformed or incomplete
 * responses, both files and state roll back to their starting offsets. */
bool youtube_process_ump(const unsigned char *data, size_t length,
                         const char *video_id, YoutubeTrackState *video,
                         YoutubeTrackState *audio);
bool youtube_process_ump_ex(const unsigned char *data, size_t length,
                            const char *video_id, YoutubeTrackState *video,
                            YoutubeTrackState *audio, const char **error);

#endif
