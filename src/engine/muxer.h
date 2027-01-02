// SPDX-License-Identifier: MIT
#ifndef CDM_MUXER_H
#define CDM_MUXER_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
  MUXER_MP4,
  MUXER_MATROSKA,
  MUXER_WEBM,
  MUXER_M4A,
  MUXER_MPEGTS
} MuxerFormat;

typedef enum {
  MUXER_OK,
  MUXER_INVALID_INPUT,
  MUXER_UNSUPPORTED,
  MUXER_IO_ERROR,
  MUXER_INTERRUPTED
} MuxerResult;

typedef struct {
  const char *language, *title;
  bool is_default, forced;
  int64_t offset_us;
} MuxerTrackMetadata;

typedef struct {
  FILE *file;
  int64_t offset_us;
  const MuxerTrackMetadata *metadata;
  const char *language; // fallback for streams with no language tag
} MuxerInput;

typedef struct {
  MuxerFormat format;
  const char *title;
  const char *artist;
  FILE *cover; // optional local JPEG or PNG at offset zero
  const _Atomic bool *cancel;
  const _Atomic bool *pause;
  int timeout_sec; // zero uses no deadline
} MuxerOptions;

/* Files are caller-owned, seekable, and positioned at zero. Output must be
 * empty and private to the caller, which flushes and publishes it on success. */
MuxerResult muxer_copy(const MuxerInput *inputs, size_t count, FILE *output,
                      const MuxerOptions *options);

/* Join self-contained, compatible capture epochs in playback order. */
MuxerResult muxer_join_epochs(FILE *const *epochs, size_t count, FILE *output,
                              const MuxerOptions *options);

#endif
