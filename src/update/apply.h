// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef UPDATE_APPLY_H
#define UPDATE_APPLY_H

#include <stdbool.h>
#include <stddef.h>

#include "../platform/install_source.h"
#include "signature.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CDM_UPDATE_APPLY_PATH_MAX 4096
#define CDM_UPDATE_APPLY_VERSION_MAX 64
#define CDM_UPDATE_SHA256_HEX_SIZE 65

typedef enum {
  CDM_UPDATE_APPLY_OK = 0,
  CDM_UPDATE_APPLY_ERROR = 1,
  CDM_UPDATE_APPLY_REFUSED = 2,
  CDM_UPDATE_APPLY_VERIFY_FAILED = 3,
} CdmUpdateApplyStatus;

/**
 * Policy gate for self-update.
 *
 * Package-managed installs (deb/rpm/pacman/flatpak/snap), source checkouts,
 * and unknown installs are refused with the exact command or guidance in
 * `error`. Only portable bundles and AppImages may be replaced by cdm itself.
 */
bool cdm_update_apply_allowed(CdmInstallSource source, char *error,
                              size_t error_size);

/** SHA-256 and size of a regular file. */
bool cdm_update_sha256_file(const char *path, char digest[CDM_UPDATE_SHA256_HEX_SIZE],
                            unsigned long long *size, char *error,
                            size_t error_size);

/**
 * Verify a downloaded asset against the manifest.
 *
 * The size and SHA-256 must match. When `signature` is non-empty it must be a
 * base64 Ed25519 signature over the 32 raw digest bytes, verified with the
 * embedded public key (`CDM_UPDATE_PUBLIC_KEY_HEX`). An unsigned asset is
 * accepted only when the manifest omits the signature.
 */
bool cdm_update_verify_file(const char *path, unsigned long long expected_size,
                            const char *expected_sha256, const char *signature,
                            char *error, size_t error_size);

/**
 * Extract a tar (or gzip-compressed tar) into `destination`.
 *
 * Only regular files and directories are accepted. Paths must be relative, may
 * not contain `..`, and must stay inside an allowlist (`bin/`, `lib/`,
 * `lib64/`, `share/`, or a top-level `cdm`/`cdm-gui`). A leading
 * `cdm-<version>/` wrapper is removed. Symlinks, hard links, device nodes, and
 * PAX/GNU extended headers are rejected.
 */
bool cdm_update_extract_archive(const char *archive, const char *destination,
                                const char *version, char *error,
                                size_t error_size);

/** Extract into `<root>/.stage-*`, then move it to `<root>/versions/<version>`. */
bool cdm_update_stage_archive(const char *archive, const char *root,
                              const char *version, char *error,
                              size_t error_size);

/**
 * Verify, stage, and atomically activate a new version.
 *
 * The previously active version directory is kept so rollback stays possible.
 * `current` is never left dangling: staging happens first, and activation uses
 * a symlink + rename.
 */
CdmUpdateApplyStatus cdm_update_apply_archive(
    const char *archive, const char *root, const char *version,
    unsigned long long expected_size, const char *sha256, const char *signature,
    char *error, size_t error_size);

/**
 * Activate the version recorded in `<root>/.previous`.
 *
 * Restores `current` to the retained version directory and makes rollback
 * reversible by recording the version that was active before this call.
 */
bool cdm_update_rollback_archive(const char *root, char *restored,
                                 size_t restored_size, char *error,
                                 size_t error_size);

/**
 * Resolve the self-managed install root.
 *
 * `CDM_UPDATE_INSTALL_ROOT` wins. Otherwise the running executable is walked
 * up to a directory containing `versions/` and a `current` symlink that
 * resolves to the executable's version directory.
 */
bool cdm_update_install_root(char *out, size_t out_size);

/** Explicit variant of the resolver, for tests. */
bool cdm_update_find_install_root(const char *exe_path, char *out,
                                  size_t out_size);

/** True when `root` looks like a versioned self-managed bundle. */
bool cdm_update_install_root_valid(const char *root);

#ifdef __cplusplus
}
#endif

#endif /* UPDATE_APPLY_H */
