// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef PLATFORM_PATHS_H
#define PLATFORM_PATHS_H

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** User-visible directories owned by cdm. */
typedef enum {
  CDM_PATH_CONFIG, /**< settings; XDG_CONFIG_HOME on Linux */
  CDM_PATH_DATA,   /**< database, downloads.db; XDG_DATA_HOME */
  CDM_PATH_CACHE,  /**< disposable data; XDG_CACHE_HOME */
  CDM_PATH_STATE,  /**< logs; XDG_STATE_HOME */
} CdmPathKind;

/**
 * Write a directory path without a trailing slash.
 *
 * Environment overrides are honoured in this order: `CDM_CONFIG_HOME`,
 * `CDM_DATA_HOME`, `CDM_CACHE_HOME`, `CDM_STATE_HOME`, then the platform
 * convention. When a `cdm.portable` marker exists next to the executable, the
 * default becomes `<exe-dir>/cdm-portable/<config|data|cache|state>`.
 */
void cdm_path_dir(CdmPathKind kind, char *out, size_t out_size);

/** Write the canonical `config.toml` path. */
void cdm_path_config_file(char *out, size_t out_size);

/** Join a filename to the data directory. */
void cdm_path_data_file(const char *name, char *out, size_t out_size);

/** Join a filename to the state directory (logs live here). */
void cdm_path_state_file(const char *name, char *out, size_t out_size);

/**
 * Write the runtime directory used for the IPC socket.
 *
 * `CDM_RUNTIME_DIR` wins, then `XDG_RUNTIME_DIR`; without either, the data
 * directory is used.
 */
void cdm_path_runtime_dir(char *out, size_t out_size);

/** Create a directory (and parents) with owner-only permissions. */
int cdm_path_ensure(CdmPathKind kind);

/** Create an arbitrary directory tree with mode 0700. */
int cdm_path_create(const char *directory);

/** Legacy pre-Phase-0 config location, used only for migration. */
void cdm_path_legacy_config_file(char *out, size_t out_size);

#ifdef _WIN32
bool cdm_path_windows_download_root(char *out, size_t out_size);
bool cdm_path_download_destination_allowed(const char *path);
void cdm_path_windows_download_dir(char *out, size_t out_size);
bool cdm_path_windows_download_dir_allowed(const char *path);
#endif

#ifdef __cplusplus
}
#endif

#endif /* PLATFORM_PATHS_H */
