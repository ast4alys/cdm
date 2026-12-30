// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#ifndef UPDATE_SERVICE_H
#define UPDATE_SERVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../platform/install_source.h"
#include "../utils/config.h"
#include "policy.h"
#include "state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A complete update status/check snapshot shared by the CLI, the daemon's
 * periodic thread, and the IPC JSON status message. */
typedef struct {
  bool ok;          /* The check completed without a transport/parse error. */
  bool checked;     /* A network request was attempted. */
  bool not_modified;/* The feed answered 304. */
  bool available;   /* The policy decision is CDM_UPDATE_UPDATE. */
  bool can_apply;
  char phase[16];
  unsigned progress;
  bool notify;      /* This process should notify about `latest_version`. */
  bool managed;     /* A package manager owns the installation. */
  bool kill_switch; /* The release feed paused this release. */
  CdmInstallSource install_source;
  CdmUpdateDecision decision;
  int64_t last_check;
  int latest_rollout;
  char current_version[64];
  char latest_version[64];
  char channel[16];
  char mode[16];
  char notes_url[CDM_UPDATE_STATE_URL_MAX];
  char asset_url[CDM_UPDATE_STATE_URL_MAX];
  char message[128];
  char error[256];
} CdmUpdateResult;

/** Initialise a result (never-checked, disabled). */
void cdm_update_result_init(CdmUpdateResult *result);

/**
 * Describe the persisted state without touching the network.
 *
 * This is what `MSG_UPDATE_STATUS_V1` and `cdm update status` report. It uses
 * the latest manifest fields stored by a previous check, so it works while
 * offline and after a daemon restart.
 */
void cdm_update_status_snapshot(const DownloadManagerConfig *config,
                                const char *current_version,
                                CdmUpdateResult *result);

/**
 * Run one check honouring `update.mode`, interval, jitter, channel, pin,
 * skip, and rollout policy.
 *
 * `force` bypasses only the interval gate; `update.mode = "off"` still makes
 * no request. Concurrent callers are serialised. A successful check updates
 * the atomic state file and sets `result->notify` once per version.
 */
bool cdm_update_check_run(const DownloadManagerConfig *config,
                          const char *current_version, bool force,
                          CdmUpdateResult *result);

/** Run a scheduled check and stage an eligible asset in download or auto mode.
 * Auto requires confirmation to restart, so it also stops at staging. */
bool cdm_update_periodic_run(const DownloadManagerConfig *config,
                             const char *current_version,
                             CdmUpdateResult *result);

typedef struct {
  const char *root;
  unsigned long wait_pid;
  bool download_only;
  bool restart;
  bool reopen;
} CdmUpdateInstallOptions;

typedef void (*CdmUpdatePhaseCallback)(const char *phase, unsigned progress,
                                       void *context);

/** Recheck the signed feed, verify the asset, and apply through the platform adapter. */
bool cdm_update_install(const DownloadManagerConfig *config,
                        const char *current_version,
                        const CdmUpdateInstallOptions *options,
                        CdmUpdatePhaseCallback report, void *context,
                        CdmUpdateResult *result);

/** JSON status object; caller frees with cdm_update_result_json_free(). */
char *cdm_update_result_json(const CdmUpdateResult *result);

/** Free a string returned by cdm_update_result_json(). */
void cdm_update_result_json_free(char *json);

/** Stable lowercase decision key used by the JSON status object. */
const char *cdm_update_decision_key(CdmUpdateDecision decision);

/** "linux", "macos", "windows", "freebsd", or "unknown". */
const char *cdm_update_platform_name(void);

/** "x86_64", "aarch64", "x86", or "unknown". */
const char *cdm_update_arch_name(void);

/**
 * NULL-terminated self-update format preference for an OS.
 *
 * Linux prefers AppImage then portable tarball; macOS prefers a zipped app
 * bundle then a DMG; Windows uses the setup executable. Pass the result
 * to cdm_update_manifest_select_asset(). An unknown OS yields an empty list,
 * which accepts any format.
 */
const char *const *cdm_update_platform_formats(const char *os);

#ifdef __cplusplus
}
#endif

#endif /* UPDATE_SERVICE_H */
