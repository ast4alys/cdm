// SPDX-License-Identifier: MIT
#ifndef CDM_MEDIA_REMUX_H
#define CDM_MEDIA_REMUX_H

#include "muxer.h"
#include "../core/queue_manager.h"

int media_remux_native(const char *input, const char *audio, const char *subtitle,
                       const char *language, const char *output,
                       MuxerFormat format, const Download *download, int timeout,
                       const MuxerTrackMetadata *renditions);

#endif
