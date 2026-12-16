// SPDX-License-Identifier: MIT
#ifndef CDM_FFMPEG_SETUP_WINDOWS_H
#define CDM_FFMPEG_SETUP_WINDOWS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>

int ffmpeg_setup_prompt(void);
int ffmpeg_setup_consent(void);
bool ffmpeg_setup_save_consent(int choice);
bool ffmpeg_setup_find_cached(char *path, size_t size);
bool ffmpeg_setup_install(const _Atomic bool *cancel, const _Atomic bool *pause);

/* Run the Windows child with the daemon's normal cancellation and cleanup. */
int spawn_windows_process(const char *const argv[], const _Atomic bool *cancel,
                          const _Atomic bool *pause, int timeout_sec);

#endif
