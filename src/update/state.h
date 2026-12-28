// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef UPDATE_STATE_H
#define UPDATE_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CDM_UPDATE_FILE_NAME "update-state.json"
#define CDM_UPDATE_STATE_SCHEMA 1
#define CDM_UPDATE_STATE_URL_MAX 2048

typedef struct {
  int64_t last_check; /* Unix seconds; 0 means never checked. */
  char etag[256];
  char feed_url[CDM_UPDATE_STATE_URL_MAX];
  char latest_version[64];
  /* Channel, notes, asset, and policy fields describe the latest manifest so
   * status can be reported without a network request (for example after a
   * daemon restart). */
  char channel[8];
  char latest_notes_url[CDM_UPDATE_STATE_URL_MAX];
  char latest_asset_url[CDM_UPDATE_STATE_URL_MAX];
  char latest_min_supported[64];
  int latest_rollout; /* 0..100; 100 for releases with no staging. */
  bool latest_kill_switch; /* The feed paused this release. */
  /* Asset metadata from the last manifest, so `cdm update download` can verify
   * without a second network request (a 304 has no body). */
  char asset_source[16];
  char latest_asset_format[16];
  unsigned long long latest_asset_size;
  char latest_asset_sha256[65];
  char latest_asset_signature[513];
  char skipped_version[64];
  char notified_version[64];
  uint32_t install_salt;
  /* Verified download and apply/rollback history. */
  char downloaded_version[64];
  char downloaded_path[CDM_UPDATE_STATE_URL_MAX];
  char installed_version[64];
  char previous_version[64];
  char previous_path[CDM_UPDATE_STATE_URL_MAX];
} CdmUpdateState;

/** Initialise an empty state. */
void cdm_update_state_init(CdmUpdateState *state);

/** Write `<state dir>/update-state.json` into `out`. */
void cdm_update_state_default_path(char *out, size_t out_size);

/**
 * Load a state file. Passing NULL uses the default path.
 *
 * A missing or corrupt file is ignored: the state is initialised to empty and
 * the function returns false, matching the "never checked" case. The caller
 * can rewrite the file on the next save.
 */
bool cdm_update_state_load(const char *path, CdmUpdateState *state);

/**
 * Atomically persist a state file: same-directory temporary file (0600),
 * flush and rename. Passing NULL uses the default path.
 */
bool cdm_update_state_save(const char *path, const CdmUpdateState *state);

/** Generate a non-zero random install salt when the state has none. */
uint32_t cdm_update_state_ensure_salt(CdmUpdateState *state);

#ifdef __cplusplus
}
#endif

#endif /* UPDATE_STATE_H */
