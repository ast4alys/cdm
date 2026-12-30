// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "service.h"

#include "../platform/thread.h"
#include "../platform/file_io.h"
#include "../platform/paths.h"
#include "../platform/spawn.h"
#include "../platform/update.h"
#include "apply.h"
#include "helper.h"
#include "../vendor/cJSON.h"
#include "checker.h"
#include "manifest.h"
#include "signature.h"
#include "version.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>
#include <time.h>

static dm_mutex_t g_check_mutex;
static once_flag g_check_once = ONCE_FLAG_INIT;

static void init_check_mutex(void) { dm_mutex_init(&g_check_mutex); }

static void ensure_check_mutex(void) {
  call_once(&g_check_once, init_check_mutex);
}

static void copy_text(char *out, size_t size, const char *text) {
  if (!out || size == 0)
    return;
  if (!text)
    text = "";
  size_t length = strlen(text);
  if (length >= size)
    length = size - 1;
  memcpy(out, text, length);
  out[length] = '\0';
}

const char *cdm_update_platform_name(void) {
#if defined(__linux__)
  return "linux";
#elif defined(__APPLE__)
  return "macos";
#elif defined(_WIN32)
  return "windows";
#elif defined(__FreeBSD__)
  return "freebsd";
#else
  return "unknown";
#endif
}

const char *cdm_update_arch_name(void) {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "aarch64";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86";
#else
  return "unknown";
#endif
}

const char *const *cdm_update_platform_formats(const char *os) {
  static const char *const linux_formats[] = {"appimage", "tarball", "zip",
                                              NULL};
  static const char *const macos_formats[] = {"zip", "dmg", NULL};
  static const char *const windows_formats[] = {"setup", NULL};
  static const char *const any_format[] = {NULL};
  if (!os)
    return any_format;
  if (strcmp(os, "linux") == 0)
    return linux_formats;
  if (strcmp(os, "macos") == 0)
    return macos_formats;
  if (strcmp(os, "windows") == 0)
    return windows_formats;
  return any_format;
}

const char *cdm_update_decision_key(CdmUpdateDecision decision) {
  switch (decision) {
  case CDM_UPDATE_UPDATE:
    return "update";
  case CDM_UPDATE_UP_TO_DATE:
    return "up_to_date";
  case CDM_UPDATE_DISABLED:
    return "disabled";
  case CDM_UPDATE_INTERVAL_PENDING:
    return "interval_pending";
  case CDM_UPDATE_CHANNEL_MISMATCH:
    return "channel_mismatch";
  case CDM_UPDATE_ROLLOUT_PENDING:
    return "rollout_pending";
  case CDM_UPDATE_PINNED:
    return "pinned";
  case CDM_UPDATE_SKIPPED:
    return "skipped";
  case CDM_UPDATE_UNSUPPORTED:
    return "unsupported";
  case CDM_UPDATE_KILLED:
    return "killed";
  case CDM_UPDATE_INVALID:
  default:
    return "invalid";
  }
}

void cdm_update_result_init(CdmUpdateResult *result) {
  if (!result)
    return;
  memset(result, 0, sizeof(*result));
  result->latest_rollout = 100;
}

static void fill_install_source(CdmUpdateResult *result) {
  result->install_source = cdm_install_source_detect();
  result->managed = cdm_install_source_is_managed(result->install_source);
}

static const char *install_format(CdmInstallSource source) {
#ifdef _WIN32
  return source == CDM_INSTALL_SOURCE_MSI ? "setup" : NULL;
#else
  if (source == CDM_INSTALL_SOURCE_APPIMAGE)
    return "appimage";
  if (source == CDM_INSTALL_SOURCE_PORTABLE)
    return "tarball";
  return NULL;
#endif
}

static void feed_urls(const DownloadManagerConfig *config, char *primary,
                      char *fallback) {
  fallback[0] = '\0';
  if (config->update_base_url[0]) {
    copy_text(primary, CDM_UPDATE_URL_MAX, config->update_base_url);
    return;
  }
  cdm_update_default_url(config->update_channel, fallback, CDM_UPDATE_URL_MAX);
  cdm_update_platform_url(config->update_channel, cdm_update_platform_name(),
                         cdm_update_arch_name(), primary, CDM_UPDATE_URL_MAX);
}

static bool state_matches_feed(const DownloadManagerConfig *config,
                               const CdmUpdateState *state) {
  char primary[CDM_UPDATE_URL_MAX], fallback[CDM_UPDATE_URL_MAX];
  feed_urls(config, primary, fallback);
  return state->feed_url[0] &&
         (strcmp(primary, state->feed_url) == 0 ||
          strcmp(fallback, state->feed_url) == 0);
}

static bool asset_is_staged(const CdmUpdateState *state) {
  return state->downloaded_path[0] &&
         strcmp(state->downloaded_version, state->latest_version) == 0 &&
         file_path_exists(state->downloaded_path);
}

static void fill_from_state(const DownloadManagerConfig *config,
                            const char *current_version,
                            const CdmUpdateState *state,
                            CdmUpdateResult *result) {
  result->last_check = state->last_check;
  if (!state_matches_feed(config, state)) {
    result->decision = CDM_UPDATE_UP_TO_DATE;
    return;
  }
  result->latest_rollout = state->latest_rollout;
  result->kill_switch = state->latest_kill_switch;
  copy_text(result->latest_version, sizeof(result->latest_version),
            state->latest_version);
  copy_text(result->notes_url, sizeof(result->notes_url),
            state->latest_notes_url);
  copy_text(result->asset_url, sizeof(result->asset_url),
            state->latest_asset_url);
  copy_text(result->current_version, sizeof(result->current_version),
            current_version);

  if (!state->latest_version[0] || !state->channel[0]) {
    result->decision = CDM_UPDATE_UP_TO_DATE;
    result->available = false;
    return;
  }

  CdmUpdatePolicy policy = {
      .mode = config->update_mode,
      .channel = config->update_channel,
      .manifest_channel = state->channel,
      .check_interval_hours = config->update_check_interval_hours,
      .pinned_version = config->update_pinned_version,
      .current_version = current_version,
      .latest_version = state->latest_version,
      .min_supported = state->latest_min_supported,
      .skipped_version = state->skipped_version,
      .rollout = state->latest_rollout,
      .kill_switch = state->latest_kill_switch,
      .install_salt = state->install_salt,
  };
  result->decision = cdm_update_decide(&policy);
  result->available = result->decision == CDM_UPDATE_UPDATE;
  const char *format = install_format(result->install_source);
  result->can_apply = result->available && format &&
                      strcmp(format, state->latest_asset_format) == 0 &&
                      state->latest_asset_signature[0];
#ifndef _WIN32
  if (result->can_apply && result->install_source == CDM_INSTALL_SOURCE_APPIMAGE)
    result->can_apply = getenv("APPIMAGE") && getenv("APPIMAGE")[0];
  if (result->can_apply && result->install_source == CDM_INSTALL_SOURCE_PORTABLE) {
    char root[CDM_UPDATE_APPLY_PATH_MAX];
    result->can_apply = cdm_update_install_root(root, sizeof(root));
  }
#endif
  if (result->available && format &&
      strcmp(format, state->latest_asset_format) == 0 && asset_is_staged(state))
    copy_text(result->phase, sizeof(result->phase), "downloaded");
}

void cdm_update_status_snapshot(const DownloadManagerConfig *config,
                                const char *current_version,
                                CdmUpdateResult *result) {
  if (!result)
    return;
  cdm_update_result_init(result);
  if (!config)
    return;
  copy_text(result->mode, sizeof(result->mode), config->update_mode);
  copy_text(result->channel, sizeof(result->channel), config->update_channel);
  copy_text(result->current_version, sizeof(result->current_version),
            current_version);
  fill_install_source(result);

  CdmUpdateState state;
  (void)cdm_update_state_load(NULL, &state);
  (void)cdm_update_state_ensure_salt(&state);
  fill_from_state(config, current_version, &state, result);
  result->ok = true;

  if (!cdm_update_mode_online(config->update_mode)) {
    result->decision = CDM_UPDATE_DISABLED;
    result->available = false;
    copy_text(result->message, sizeof(result->message),
              cdm_update_decision_message(result->decision));
  } else if (!result->latest_version[0]) {
    result->decision = CDM_UPDATE_UP_TO_DATE;
    result->available = false;
    copy_text(result->message, sizeof(result->message),
              "no update information yet");
  } else {
    copy_text(result->message, sizeof(result->message),
              cdm_update_decision_message(result->decision));
  }
#ifdef _WIN32
  if (result->available) {
    char status[1024];
    cdm_path_state_file("update-error", status, sizeof(status));
    char *saved_error = file_read_bounded(status, sizeof(result->error) - 1);
    if (saved_error) {
      copy_text(result->phase, sizeof(result->phase), "failed");
      copy_text(result->error, sizeof(result->error), saved_error);
      free(saved_error);
    }
  }
#endif
}

static void fill_decision_message(CdmUpdateResult *result) {
  if (!result->latest_version[0] &&
      result->decision == CDM_UPDATE_UP_TO_DATE) {
    copy_text(result->message, sizeof(result->message),
              "no update information yet");
    return;
  }
  copy_text(result->message, sizeof(result->message),
            cdm_update_decision_message(result->decision));
}

static bool check_run_locked(const DownloadManagerConfig *config,
                             const char *current_version, bool force,
                             CdmUpdateResult *result) {
  if (!result)
    return false;
  cdm_update_result_init(result);
  if (!config) {
    copy_text(result->error, sizeof(result->error), "missing configuration");
    return false;
  }

  copy_text(result->mode, sizeof(result->mode), config->update_mode);
  copy_text(result->channel, sizeof(result->channel), config->update_channel);
  copy_text(result->current_version, sizeof(result->current_version),
            current_version);
  fill_install_source(result);

  CdmUpdateState state;
  (void)cdm_update_state_load(NULL, &state);
  (void)cdm_update_state_ensure_salt(&state);
  result->last_check = state.last_check;

  if (!cdm_update_mode_online(config->update_mode)) {
    result->ok = true;
    result->decision = CDM_UPDATE_DISABLED;
    fill_decision_message(result);
    return true;
  }

  const char *source = cdm_install_source_name(result->install_source);
  bool cache_matches = state_matches_feed(config, &state) &&
                       strcmp(source, state.asset_source) == 0;
  int64_t now = (int64_t)time(NULL);
  if (!force && (!state.feed_url[0] || cache_matches) &&
      !cdm_update_should_check(config->update_mode,
                               config->update_check_interval_hours,
                               state.install_salt, now, state.last_check)) {
    fill_from_state(config, current_version, &state, result);
    result->ok = true;
    result->decision = CDM_UPDATE_INTERVAL_PENDING;
    fill_decision_message(result);
    return true;
  }

  char primary[CDM_UPDATE_URL_MAX], fallback[CDM_UPDATE_URL_MAX];
  feed_urls(config, primary, fallback);
  const char *url = primary;

  char user_agent[256];
  snprintf(user_agent, sizeof(user_agent), "cdm/%s (%s; %s; %s)",
           current_version ? current_version : "", cdm_update_platform_name(),
           cdm_update_arch_name(), config->update_channel);

  char *body = malloc(CDM_UPDATE_MANIFEST_MAX_BYTES + 1);
  if (!body) {
    copy_text(result->error, sizeof(result->error), "out of memory");
    return false;
  }

  size_t body_size = 0;
  char etag[CDM_UPDATE_ETAG_MAX] = {0};
  char error[256] = {0};
  result->checked = true;
  const char *validator = !force && cache_matches && strcmp(url, state.feed_url) == 0 &&
                                  state.latest_version[0] ? state.etag : NULL;
  CdmUpdateFetchResult fetched =
      cdm_update_fetch(url, validator, user_agent, config, body,
                       CDM_UPDATE_MANIFEST_MAX_BYTES + 1, &body_size, etag,
                       sizeof(etag), error, sizeof(error));
  if (fetched == CDM_UPDATE_FETCH_NOT_FOUND && fallback[0]) {
    url = fallback;
    validator = !force && cache_matches && strcmp(url, state.feed_url) == 0 &&
                          state.latest_version[0] ? state.etag : NULL;
    fetched = cdm_update_fetch(url, validator, user_agent, config, body,
                               CDM_UPDATE_MANIFEST_MAX_BYTES + 1, &body_size,
                               etag, sizeof(etag), error, sizeof(error));
  }

  state.last_check = now;
  result->last_check = now;

  if (fetched != CDM_UPDATE_FETCH_OK &&
      (fetched != CDM_UPDATE_FETCH_NOT_MODIFIED || !validator || !validator[0])) {
    copy_text(result->error, sizeof(result->error),
              error[0] ? error : "unexpected update feed response");
    (void)cdm_update_state_save(NULL, &state);
    free(body);
    return false;
  }

  if (fetched == CDM_UPDATE_FETCH_NOT_MODIFIED) {
    (void)cdm_update_state_save(NULL, &state);
    result->not_modified = true;
    fill_from_state(config, current_version, &state, result);
    result->ok = true;
    if (result->decision == CDM_UPDATE_UPDATE && state.latest_version[0] &&
        strcmp(state.notified_version, state.latest_version) != 0) {
      copy_text(state.notified_version, sizeof(state.notified_version),
                state.latest_version);
      result->notify = true;
      (void)cdm_update_state_save(NULL, &state);
    }
    fill_decision_message(result);
    free(body);
    return true;
  }

  CdmUpdateManifest *manifest = malloc(sizeof(*manifest));
  if (!manifest || !cdm_update_fetch_signature(url, user_agent, config, body,
                                               body_size, error, sizeof(error)) ||
      !cdm_update_manifest_parse(body, body_size, manifest, error, sizeof(error))) {
    copy_text(result->error, sizeof(result->error),
              manifest ? error : "out of memory");
    (void)cdm_update_state_save(NULL, &state);
    free(manifest);
    free(body);
    return false;
  }
  free(body);
  copy_text(state.feed_url, sizeof(state.feed_url), url);
  copy_text(state.asset_source, sizeof(state.asset_source), source);
  copy_text(state.etag, sizeof(state.etag), etag);

  copy_text(state.latest_version, sizeof(state.latest_version),
            manifest->version);
  copy_text(state.channel, sizeof(state.channel), manifest->channel);
  copy_text(state.latest_notes_url, sizeof(state.latest_notes_url),
            manifest->notes_url);
  copy_text(state.latest_min_supported, sizeof(state.latest_min_supported),
            manifest->min_supported);
  state.latest_rollout = manifest->rollout;
  state.latest_kill_switch = manifest->kill_switch;
  const char *format = install_format(result->install_source);
  const char *const install_formats[] = {format, NULL};
  const CdmUpdateAsset *asset = cdm_update_manifest_select_asset(
      manifest, cdm_update_platform_name(), cdm_update_arch_name(),
      format ? install_formats : cdm_update_platform_formats(cdm_update_platform_name()));
  if (!asset || strcmp(state.downloaded_version, manifest->version) != 0 ||
      strcmp(state.latest_asset_format, asset->format) != 0 ||
      strcmp(state.latest_asset_sha256, asset->sha256) != 0 ||
      strcmp(state.latest_asset_signature, asset->signature) != 0 ||
      state.latest_asset_size != asset->size) {
    state.downloaded_version[0] = '\0';
    state.downloaded_path[0] = '\0';
  }
  state.latest_asset_url[0] = '\0';
  state.latest_asset_format[0] = '\0';
  state.latest_asset_sha256[0] = '\0';
  state.latest_asset_signature[0] = '\0';
  state.latest_asset_size = 0;
  if (asset) {
    copy_text(state.latest_asset_url, sizeof(state.latest_asset_url),
              asset->url);
    copy_text(state.latest_asset_format, sizeof(state.latest_asset_format),
              asset->format);
    copy_text(state.latest_asset_sha256, sizeof(state.latest_asset_sha256),
              asset->sha256);
    copy_text(state.latest_asset_signature,
              sizeof(state.latest_asset_signature), asset->signature);
    state.latest_asset_size = asset->size;
  }
  fill_from_state(config, current_version, &state, result);
  free(manifest);

  if (result->decision == CDM_UPDATE_UPDATE &&
      strcmp(state.notified_version, state.latest_version) != 0) {
    copy_text(state.notified_version, sizeof(state.notified_version),
              state.latest_version);
    result->notify = true;
  }
  if (!cdm_update_state_save(NULL, &state)) {
    copy_text(result->error, sizeof(result->error), "could not store verified update metadata");
    result->available = result->can_apply = result->notify = false;
    return false;
  }

  result->ok = true;
  fill_decision_message(result);
  return true;
}

bool cdm_update_check_run(const DownloadManagerConfig *config,
                          const char *current_version, bool force,
                          CdmUpdateResult *result) {
  ensure_check_mutex();
  dm_mutex_lock(&g_check_mutex);
  bool ok = check_run_locked(config, current_version, force, result);
  dm_mutex_unlock(&g_check_mutex);
  return ok;
}

typedef struct {
  CdmUpdatePhaseCallback report;
  void *context;
  unsigned long long size;
  unsigned percentage;
} UpdateProgress;

static void download_progress(unsigned long long bytes, void *context) {
  UpdateProgress *progress = context;
  unsigned percentage = (unsigned)(bytes * 100 / progress->size);
  if (percentage != progress->percentage) {
    progress->percentage = percentage;
    progress->report("downloading", percentage, progress->context);
  }
}

static bool install_asset_locked(const DownloadManagerConfig *config,
                                 const char *current_version,
                                 const CdmUpdateInstallOptions *options,
                                 CdmUpdatePhaseCallback report, void *context,
                                 CdmUpdateResult *result) {
  const char *format = install_format(result->install_source);
  CdmUpdateState state;
  if (!format || !cdm_update_state_load(NULL, &state) ||
      !state_matches_feed(config, &state) ||
      strcmp(state.latest_asset_format, format) != 0 ||
      !state.latest_asset_size || !state.latest_asset_signature[0]) {
    copy_text(result->error, sizeof(result->error),
              "the signed feed has no compatible signed update asset");
    return false;
  }
  if (!cdm_update_verify_digest_hex(state.latest_asset_sha256,
                                    state.latest_asset_signature, result->error,
                                    sizeof(result->error)))
    return false;
  char restart_exe[CDM_UPDATE_APPLY_PATH_MAX];
#ifndef _WIN32
  char root[CDM_UPDATE_APPLY_PATH_MAX] = {0};
  char backup[sizeof(state.previous_path)];
  if (!options->download_only) {
    if (result->install_source == CDM_INSTALL_SOURCE_APPIMAGE) {
      const char *target = getenv("APPIMAGE");
      if (!target || !file_resolve_existing(target, restart_exe, sizeof(restart_exe)) ||
          snprintf(backup, sizeof(backup), "%s.previous", restart_exe) >=
              (int)sizeof(backup)) {
        copy_text(result->error, sizeof(result->error), "could not locate the installed AppImage");
        return false;
      }
    } else {
      bool valid = options->root
                       ? cdm_update_install_root_valid(options->root)
                       : cdm_update_install_root(root, sizeof(root));
      if (!valid || snprintf(restart_exe, sizeof(restart_exe), "%s/current/bin/cdm",
                             options->root ? options->root : root) >=
                        (int)sizeof(restart_exe)) {
        copy_text(result->error, sizeof(result->error), "no versioned portable install was found");
        return false;
      }
    }
  }
#else
  (void)current_version;
  if (!options->download_only) {
    get_self_exe_path(restart_exe, sizeof(restart_exe));
    if (!restart_exe[0]) {
      copy_text(result->error, sizeof(result->error), "could not locate the installed cdm executable");
      return false;
    }
  }
#endif

  char directory[CDM_UPDATE_APPLY_PATH_MAX];
  char state_dir[1024];
  cdm_path_dir(CDM_PATH_STATE, state_dir, sizeof(state_dir));
  char destination[sizeof(state.downloaded_path)];
  const char *filename = strcmp(format, "setup") == 0 ? "cdm-setup.exe" :
                         strcmp(format, "appimage") == 0 ? "cdm.AppImage" : "cdm.tar.gz";
  if (snprintf(directory, sizeof(directory), "%s/updates/%s", state_dir,
               state.latest_version) >= (int)sizeof(directory) ||
      snprintf(destination, sizeof(destination), "%s/%s", directory, filename) >=
          (int)sizeof(destination) || file_ensure_directory(directory) != 0) {
    copy_text(result->error, sizeof(result->error), "could not prepare the update download directory");
    return false;
  }

  char detail[256] = {0};
  bool verified = false;
  if (file_path_exists(destination)) {
    report("verifying", 0, context);
    verified = cdm_update_verify_file(destination, state.latest_asset_size,
                                      state.latest_asset_sha256,
                                      state.latest_asset_signature, detail, sizeof(detail));
  }
  if (!verified) {
    report("downloading", 0, context);
    UpdateProgress progress = {.report = report, .context = context,
                               .size = state.latest_asset_size};
    if (cdm_update_download_with_progress(state.latest_asset_url, destination,
            state.latest_asset_size, config, result->error, sizeof(result->error),
            download_progress, &progress) != CDM_UPDATE_FETCH_OK)
      return false;
    report("verifying", 0, context);
    if (!cdm_update_verify_file(destination, state.latest_asset_size,
                                state.latest_asset_sha256,
                                state.latest_asset_signature, detail, sizeof(detail))) {
      snprintf(result->error, sizeof(result->error), "Update verification failed: %.220s", detail);
      (void)file_remove(destination);
      return false;
    }
  }
  copy_text(state.downloaded_path, sizeof(state.downloaded_path), destination);
  copy_text(state.downloaded_version, sizeof(state.downloaded_version), state.latest_version);
  if (options->download_only) {
    if (!cdm_update_state_save(NULL, &state)) {
      copy_text(result->error, sizeof(result->error), "could not save the verified download status");
      return false;
    }
    return true;
  }

  report("applying", 0, context);
#ifdef _WIN32
  return cdm_platform_update_spawn_setup(
      destination, restart_exe, state.latest_asset_size, state.latest_asset_sha256,
      state.latest_asset_signature, options->wait_pid, result->error, sizeof(result->error));
#else
  if (result->install_source == CDM_INSTALL_SOURCE_APPIMAGE) {
    if (!cdm_platform_update_replace_file(restart_exe, destination, backup,
                                          result->error, sizeof(result->error)))
      return false;
    copy_text(state.previous_path, sizeof(state.previous_path), backup);
    copy_text(state.previous_version, sizeof(state.previous_version),
              state.installed_version[0] ? state.installed_version : current_version);
  } else {
    const char *install_root = options->root ? options->root : root;
    if (cdm_update_apply_archive(destination, install_root, state.latest_version,
                                state.latest_asset_size, state.latest_asset_sha256,
                                state.latest_asset_signature, result->error,
                                sizeof(result->error)) != CDM_UPDATE_APPLY_OK)
      return false;
    state.previous_path[0] = '\0';
    (void)cdm_platform_update_previous(install_root, state.previous_version,
                                       sizeof(state.previous_version));
  }
  copy_text(state.installed_version, sizeof(state.installed_version), state.latest_version);
  if (!cdm_update_state_save(NULL, &state)) {
    copy_text(result->error, sizeof(result->error), "update installed, but its rollback status could not be saved");
    return false;
  }
  if (options->restart &&
      cdm_update_spawn_restart(restart_exe, options->wait_pid, options->reopen) != 0) {
    copy_text(result->error, sizeof(result->error), "update installed, but the restart helper could not start");
    return false;
  }
  return true;
#endif
}

static bool install_locked(const DownloadManagerConfig *config,
                           const char *current_version,
                           const CdmUpdateInstallOptions *options,
                           CdmUpdatePhaseCallback report, void *context,
                           CdmUpdateResult *result) {
  cdm_update_result_init(result);
  fill_install_source(result);
  if (!cdm_update_apply_allowed(result->install_source, result->error,
                                sizeof(result->error)))
    return false;
  if (!install_format(result->install_source)) {
    copy_text(result->error, sizeof(result->error),
              "automatic installation is unavailable for this install source");
    return false;
  }
#ifdef _WIN32
  char failure_path[1024];
  cdm_path_state_file("update-error", failure_path, sizeof(failure_path));
  (void)file_remove(failure_path);
#endif
  report("checking", 0, context);
  if (!check_run_locked(config, current_version, true, result))
    return false;
  if (!result->available) {
    copy_text(result->error, sizeof(result->error), result->message);
    return false;
  }

  return install_asset_locked(config, current_version, options, report,
                              context, result);
}

bool cdm_update_install(const DownloadManagerConfig *config,
                        const char *current_version,
                        const CdmUpdateInstallOptions *options,
                        CdmUpdatePhaseCallback report, void *context,
                        CdmUpdateResult *result) {
  ensure_check_mutex();
  dm_mutex_lock(&g_check_mutex);
  bool ok = install_locked(config, current_version, options, report, context,
                           result);
  dm_mutex_unlock(&g_check_mutex);
  result->ok = ok;
  return ok;
}

static void ignore_progress(const char *phase, unsigned progress, void *context) {
  (void)phase;
  (void)progress;
  (void)context;
}

bool cdm_update_periodic_run(const DownloadManagerConfig *config,
                             const char *current_version,
                             CdmUpdateResult *result) {
  ensure_check_mutex();
  dm_mutex_lock(&g_check_mutex);
  bool ok = check_run_locked(config, current_version, false, result);
  if (ok && result->checked && result->can_apply &&
      strcmp(result->phase, "downloaded") != 0 &&
      (strcmp(config->update_mode, "download") == 0 ||
       strcmp(config->update_mode, "auto") == 0)) {
    const CdmUpdateInstallOptions options = {.download_only = true};
    if (install_asset_locked(config, current_version, &options, ignore_progress,
                             NULL, result)) {
      copy_text(result->phase, sizeof(result->phase), "downloaded");
      result->notify = true;
    } else {
      ok = false;
    }
  }
  dm_mutex_unlock(&g_check_mutex);
  result->ok = ok;
  return ok;
}

char *cdm_update_result_json(const CdmUpdateResult *result) {
  if (!result)
    return NULL;
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return NULL;
  bool ok = cJSON_AddBoolToObject(root, "ok", result->ok) &&
            cJSON_AddBoolToObject(root, "checked", result->checked) &&
            cJSON_AddBoolToObject(root, "not_modified",
                                  result->not_modified) &&
            cJSON_AddBoolToObject(root, "available", result->available) &&
            cJSON_AddBoolToObject(root, "notify", result->notify) &&
            cJSON_AddBoolToObject(root, "managed", result->managed) &&
            cJSON_AddBoolToObject(root, "kill_switch",
                                  result->kill_switch) &&
            cJSON_AddBoolToObject(root, "can_apply", result->can_apply) &&
            cJSON_AddStringToObject(root, "phase", result->phase) &&
            cJSON_AddNumberToObject(root, "progress", result->progress) &&
            cJSON_AddStringToObject(
                root, "install_source",
                cdm_install_source_name(result->install_source)) &&
            cJSON_AddStringToObject(
                root, "update_command",
                cdm_install_source_update_command(result->install_source)) &&
            cJSON_AddStringToObject(root, "current_version",
                                    result->current_version) &&
            cJSON_AddStringToObject(root, "latest_version",
                                    result->latest_version) &&
            cJSON_AddStringToObject(root, "channel", result->channel) &&
            cJSON_AddStringToObject(root, "mode", result->mode) &&
            cJSON_AddStringToObject(
                root, "decision",
                cdm_update_decision_key(result->decision)) &&
            cJSON_AddStringToObject(root, "message", result->message) &&
            cJSON_AddStringToObject(root, "notes_url", result->notes_url) &&
            cJSON_AddStringToObject(root, "asset_url", result->asset_url) &&
            cJSON_AddStringToObject(root, "error", result->error) &&
            cJSON_AddNumberToObject(root, "last_check",
                                    (double)result->last_check) &&
            cJSON_AddNumberToObject(root, "rollout", result->latest_rollout);
  char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
  cJSON_Delete(root);
  return json;
}

void cdm_update_result_json_free(char *json) {
  if (json)
    cJSON_free(json);
}
