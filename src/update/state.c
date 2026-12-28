// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "state.h"

#include "../platform/paths.h"
#include "../vendor/cJSON.h"

#include "../platform/file_io.h"
#include "../platform/thread.h"

#include <openssl/rand.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CDM_UPDATE_STATE_MAX_BYTES (64 * 1024)

void cdm_update_state_init(CdmUpdateState *state) {
  if (!state)
    return;
  memset(state, 0, sizeof(*state));
  state->latest_rollout = 100;
}

void cdm_update_state_default_path(char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  cdm_path_state_file(CDM_UPDATE_FILE_NAME, out, out_size);
}

static bool copy_bounded(char *out, size_t out_size, const cJSON *item) {
  if (!cJSON_IsString(item) || !item->valuestring)
    return false;
  size_t length = strlen(item->valuestring);
  if (length >= out_size)
    return false;
  memcpy(out, item->valuestring, length + 1);
  return true;
}

static bool read_state_file(const char *path, CdmUpdateState *state) {
  size_t length = 0;
  char *buffer = file_read_bounded_sized(path, CDM_UPDATE_STATE_MAX_BYTES, &length);
  if (!buffer)
    return false;
  cJSON *root = cJSON_ParseWithLength(buffer, length + 1);
  free(buffer);
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    return false;
  }

  CdmUpdateState parsed;
  cdm_update_state_init(&parsed);
  bool ok = true;
  cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema");
  if (schema && (!cJSON_IsNumber(schema) || schema->valuedouble !=
                                                CDM_UPDATE_STATE_SCHEMA))
    ok = false;

  cJSON *last_check = cJSON_GetObjectItemCaseSensitive(root, "last_check");
  if (last_check) {
    if (!cJSON_IsNumber(last_check) || last_check->valuedouble < 0 ||
        last_check->valuedouble > 9007199254740991.0) {
      ok = false;
    } else {
      parsed.last_check = (int64_t)last_check->valuedouble;
    }
  }

  cJSON *feed = cJSON_GetObjectItemCaseSensitive(root, "feed_url");
  if (feed && !copy_bounded(parsed.feed_url, sizeof(parsed.feed_url), feed))
    ok = false;
  cJSON *etag = cJSON_GetObjectItemCaseSensitive(root, "etag");
  if (etag && !copy_bounded(parsed.etag, sizeof(parsed.etag), etag))
    ok = false;
  cJSON *latest = cJSON_GetObjectItemCaseSensitive(root, "latest_version");
  if (latest &&
      !copy_bounded(parsed.latest_version, sizeof(parsed.latest_version),
                    latest))
    ok = false;
  cJSON *channel = cJSON_GetObjectItemCaseSensitive(root, "channel");
  if (channel && !copy_bounded(parsed.channel, sizeof(parsed.channel), channel))
    ok = false;
  cJSON *notes = cJSON_GetObjectItemCaseSensitive(root, "latest_notes_url");
  if (notes && !copy_bounded(parsed.latest_notes_url,
                             sizeof(parsed.latest_notes_url), notes))
    ok = false;
  cJSON *asset = cJSON_GetObjectItemCaseSensitive(root, "latest_asset_url");
  if (asset && !copy_bounded(parsed.latest_asset_url,
                             sizeof(parsed.latest_asset_url), asset))
    ok = false;
  cJSON *minimum =
      cJSON_GetObjectItemCaseSensitive(root, "latest_min_supported");
  if (minimum &&
      !copy_bounded(parsed.latest_min_supported,
                    sizeof(parsed.latest_min_supported), minimum))
    ok = false;
  cJSON *asset_source = cJSON_GetObjectItemCaseSensitive(root, "asset_source");
  if (asset_source && !copy_bounded(parsed.asset_source, sizeof(parsed.asset_source), asset_source))
    ok = false;
  cJSON *asset_format =
      cJSON_GetObjectItemCaseSensitive(root, "latest_asset_format");
  if (asset_format &&
      !copy_bounded(parsed.latest_asset_format,
                    sizeof(parsed.latest_asset_format), asset_format))
    ok = false;
  cJSON *asset_size =
      cJSON_GetObjectItemCaseSensitive(root, "latest_asset_size");
  if (asset_size) {
    if (!cJSON_IsNumber(asset_size) || asset_size->valuedouble < 0 ||
        asset_size->valuedouble > 9007199254740991.0 ||
        asset_size->valuedouble !=
            (double)(unsigned long long)asset_size->valuedouble) {
      ok = false;
    } else {
      parsed.latest_asset_size = (unsigned long long)asset_size->valuedouble;
    }
  }
  cJSON *asset_sha256 =
      cJSON_GetObjectItemCaseSensitive(root, "latest_asset_sha256");
  if (asset_sha256 &&
      !copy_bounded(parsed.latest_asset_sha256,
                    sizeof(parsed.latest_asset_sha256), asset_sha256))
    ok = false;
  cJSON *asset_signature =
      cJSON_GetObjectItemCaseSensitive(root, "latest_asset_signature");
  if (asset_signature &&
      !copy_bounded(parsed.latest_asset_signature,
                    sizeof(parsed.latest_asset_signature), asset_signature))
    ok = false;
  cJSON *downloaded_version =
      cJSON_GetObjectItemCaseSensitive(root, "downloaded_version");
  if (downloaded_version &&
      !copy_bounded(parsed.downloaded_version,
                    sizeof(parsed.downloaded_version), downloaded_version))
    ok = false;
  cJSON *downloaded_path =
      cJSON_GetObjectItemCaseSensitive(root, "downloaded_path");
  if (downloaded_path &&
      !copy_bounded(parsed.downloaded_path, sizeof(parsed.downloaded_path),
                    downloaded_path))
    ok = false;
  cJSON *installed_version =
      cJSON_GetObjectItemCaseSensitive(root, "installed_version");
  if (installed_version &&
      !copy_bounded(parsed.installed_version,
                    sizeof(parsed.installed_version), installed_version))
    ok = false;
  cJSON *previous_version =
      cJSON_GetObjectItemCaseSensitive(root, "previous_version");
  if (previous_version &&
      !copy_bounded(parsed.previous_version, sizeof(parsed.previous_version),
                    previous_version))
    ok = false;
  cJSON *previous_path =
      cJSON_GetObjectItemCaseSensitive(root, "previous_path");
  if (previous_path &&
      !copy_bounded(parsed.previous_path, sizeof(parsed.previous_path),
                    previous_path))
    ok = false;
  cJSON *rollout = cJSON_GetObjectItemCaseSensitive(root, "latest_rollout");
  if (rollout) {
    if (!cJSON_IsNumber(rollout) || rollout->valuedouble < 0 ||
        rollout->valuedouble > 100 ||
        rollout->valuedouble != (double)(int)rollout->valuedouble) {
      ok = false;
    } else {
      parsed.latest_rollout = (int)rollout->valuedouble;
    }
  }
  cJSON *kill_switch =
      cJSON_GetObjectItemCaseSensitive(root, "latest_kill_switch");
  if (kill_switch) {
    if (!cJSON_IsBool(kill_switch)) {
      ok = false;
    } else {
      parsed.latest_kill_switch = cJSON_IsTrue(kill_switch);
    }
  }
  cJSON *skipped = cJSON_GetObjectItemCaseSensitive(root, "skipped_version");
  if (skipped &&
      !copy_bounded(parsed.skipped_version, sizeof(parsed.skipped_version),
                    skipped))
    ok = false;
  cJSON *notified = cJSON_GetObjectItemCaseSensitive(root, "notified_version");
  if (notified &&
      !copy_bounded(parsed.notified_version, sizeof(parsed.notified_version),
                    notified))
    ok = false;
  cJSON *salt = cJSON_GetObjectItemCaseSensitive(root, "install_salt");
  if (salt) {
    if (!cJSON_IsNumber(salt) || salt->valuedouble < 0 ||
        salt->valuedouble > 4294967295.0 ||
        salt->valuedouble != (double)(uint32_t)salt->valuedouble) {
      ok = false;
    } else {
      parsed.install_salt = (uint32_t)salt->valuedouble;
    }
  }

  cJSON_Delete(root);
  if (!ok)
    return false;
  *state = parsed;
  return true;
}

bool cdm_update_state_load(const char *path, CdmUpdateState *state) {
  if (!state)
    return false;
  cdm_update_state_init(state);
  char default_path[1024];
  if (!path) {
    cdm_update_state_default_path(default_path, sizeof(default_path));
    path = default_path;
  }
  if (!path || !path[0])
    return false;
  return read_state_file(path, state);
}

bool cdm_update_state_save(const char *path, const CdmUpdateState *state) {
  if (!state)
    return false;
  char default_path[1024];
  if (!path) {
    cdm_update_state_default_path(default_path, sizeof(default_path));
    path = default_path;
  }
  char directory[4096];
  if (!path[0] || snprintf(directory, sizeof(directory), "%s", path) >=
                      (int)sizeof(directory))
    return false;
  char *separator = strrchr(directory, '/');
#ifdef _WIN32
  char *backslash = strrchr(directory, '\\');
  if (backslash && (!separator || backslash > separator))
    separator = backslash;
#endif
  if (separator && separator > directory) {
#ifdef _WIN32
    if (separator == directory + 2 && directory[1] == ':')
      ++separator;
#endif
    *separator = '\0';
    if (file_ensure_directory(directory) != 0)
      return false;
  }

  cJSON *root = cJSON_CreateObject();
  bool ok = root && cJSON_AddNumberToObject(root, "schema",
                                       CDM_UPDATE_STATE_SCHEMA) &&
       cJSON_AddNumberToObject(root, "last_check",
                               (double)state->last_check) &&
       cJSON_AddStringToObject(root, "feed_url", state->feed_url) &&
       cJSON_AddStringToObject(root, "etag", state->etag) &&
       cJSON_AddStringToObject(root, "latest_version",
                               state->latest_version) &&
       cJSON_AddStringToObject(root, "channel", state->channel) &&
       cJSON_AddStringToObject(root, "latest_notes_url",
                               state->latest_notes_url) &&
       cJSON_AddStringToObject(root, "latest_asset_url",
                               state->latest_asset_url) &&
       cJSON_AddStringToObject(root, "latest_min_supported",
                               state->latest_min_supported) &&
       cJSON_AddStringToObject(root, "asset_source", state->asset_source) &&
       cJSON_AddStringToObject(root, "latest_asset_format",
                               state->latest_asset_format) &&
       cJSON_AddNumberToObject(root, "latest_asset_size",
                               (double)state->latest_asset_size) &&
       cJSON_AddStringToObject(root, "latest_asset_sha256",
                               state->latest_asset_sha256) &&
       cJSON_AddStringToObject(root, "latest_asset_signature",
                               state->latest_asset_signature) &&
       cJSON_AddNumberToObject(root, "latest_rollout",
                               state->latest_rollout) &&
       cJSON_AddBoolToObject(root, "latest_kill_switch",
                             state->latest_kill_switch) &&
       cJSON_AddStringToObject(root, "skipped_version",
                               state->skipped_version) &&
       cJSON_AddStringToObject(root, "notified_version",
                               state->notified_version) &&
       cJSON_AddNumberToObject(root, "install_salt",
                               (double)state->install_salt) &&
       cJSON_AddStringToObject(root, "downloaded_version",
                               state->downloaded_version) &&
       cJSON_AddStringToObject(root, "downloaded_path",
                               state->downloaded_path) &&
       cJSON_AddStringToObject(root, "installed_version",
                               state->installed_version) &&
       cJSON_AddStringToObject(root, "previous_version",
                               state->previous_version) &&
       cJSON_AddStringToObject(root, "previous_path",
                               state->previous_path);
  char *text = ok ? cJSON_PrintUnformatted(root) : NULL;
  cJSON_Delete(root);
  ok = text && file_write_replace(path, text, strlen(text));
  cJSON_free(text);
  return ok;
}

uint32_t cdm_update_state_ensure_salt(CdmUpdateState *state) {
  if (!state)
    return 0;
  if (state->install_salt != 0)
    return state->install_salt;

  uint32_t salt = 0;
  if (RAND_bytes((unsigned char *)&salt, sizeof(salt)) != 1 || salt == 0) {
    uint64_t seed = (uint64_t)time(NULL) ^ (dm_current_process_id() << 16);
    seed ^= seed >> 33;
    seed *= 0xff51afd7ed558ccdULL;
    salt = (uint32_t)(seed ^ (seed >> 32));
  }
  if (salt == 0)
    salt = 1;
  state->install_salt = salt;
  return salt;
}
