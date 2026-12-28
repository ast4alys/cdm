// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_UPDATE_H
#define PLATFORM_UPDATE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Platform primitives for the verified update path.
 *
 * A self-managed POSIX bundle uses this on-disk layout (Windows mirrors it
 * with `\` separators and `bin\cdm.exe`):
 *
 *   <root>/versions/<version>/bin/cdm
 *   <root>/versions/<version>/bin/cdm-gui
 *   <root>/current -> versions/<version>
 *   <root>/.previous             (the version to return to)
 *
 * `current` is swapped with a same-directory symlink + rename, so a crash
 * leaves either the old or the new version active, never a dangling pointer.
 * The previous version directory is retained for `cdm update rollback`.
 */

/**
 * Point `<root>/current` at `versions/<version>`.
 *
 * Reads the version that is active before the swap into `previous` (empty when
 * `current` did not exist). The swap is atomic via a temporary symlink and
 * `rename()`. Returns false without touching `current` on any error.
 */
bool cdm_platform_update_activate(const char *root, const char *version,
                                  char *previous, size_t previous_size,
                                  char *error, size_t error_size);

/** Read `<root>/.previous`; returns false when no rollback target is recorded. */
bool cdm_platform_update_previous(const char *root, char *out,
                                  size_t out_size);

/**
 * Atomically replace `target` with `new_file`, keeping the old file at
 * `backup` (which must be on the same filesystem). On failure the original
 * target is restored.
 *
 * Used for AppImage-style single-file installs.
 */
bool cdm_platform_update_replace_file(const char *target, const char *new_file,
                                      const char *backup, char *error,
                                      size_t error_size);

/** Restore `target` from `backup`; used by AppImage rollback. */
bool cdm_platform_update_restore_file(const char *target, const char *backup,
                                      char *error, size_t error_size);

#ifdef _WIN32
bool cdm_platform_update_spawn_setup(const char *setup, const char *installed,
                                      unsigned long long size, const char *sha256,
                                      const char *signature, unsigned long wait_pid,
                                      char *error, size_t error_size);
int cdm_platform_update_run_setup(const char *setup, const char *installed,
                                   unsigned long long size, const char *verification,
                                   unsigned long wait_pid);
#endif

#if defined(__APPLE__)
/**
 * Replace a macOS `.app` bundle with a staged bundle.
 *
 * `bundle` (for example `/Applications/cdm.app`) is moved to `backup`, then
 * `staged_bundle` is renamed into place. Both paths must be on the same
 * filesystem. On failure the original bundle is restored. `backup` may not
 * already exist.
 */
bool cdm_platform_update_bundle_replace(const char *bundle,
                                        const char *staged_bundle,
                                        const char *backup, char *error,
                                        size_t error_size);

/**
 * Restore a `.app` bundle from `backup`.
 *
 * The currently active bundle is retained as `<bundle>.replaced` so a failed
 * restore is reversible; callers may remove that path after a successful
 * relaunch.
 */
bool cdm_platform_update_bundle_restore(const char *bundle, const char *backup,
                                        char *error, size_t error_size);
#endif /* __APPLE__ */

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_UPDATE_H */
