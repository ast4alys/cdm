// SPDX-License-Identifier: MIT
#ifndef CDM_MEDIA_ASSETS_H
#define CDM_MEDIA_ASSETS_H

#ifdef _WIN32
#include "muxer.h"
#include "../core/queue_manager.h"
#include "../platform/media_storage.h"

bool media_asset_reset(MediaStage *stage, const char *name, uint64_t size,
                       FileIdentity *identity);
bool media_asset_identity(MediaStage *stage, const char *name, FileIdentity *identity);
int media_asset_remux(Download *d, MediaStage *stage, const char *input,
                      const char *audio, const char *subtitle, const char *language,
                      const char *output, MuxerFormat format,
                      const MuxerTrackMetadata *renditions);
bool media_output_path(const char *original, const char *suffix, char *out,
                       size_t capacity);
bool media_job_path_allowed(const char *destination, DownloadMediaKind kind);
int media_publish_assets(Download *d, MediaStage *stage, const char *primary,
                         const char *path, const char *companion,
                         const char *companion_path);
void media_discard_assets(MediaStage *stage);
void media_close_assets(Download *d, MediaStage *stage, int result);
void media_discard_job_assets(uint32_t job, const char *reservation,
                              const FileIdentity *identity);

#endif
#endif
