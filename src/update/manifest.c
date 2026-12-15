// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "manifest.h"

#include "version.h"

#include "../vendor/cJSON.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool copy_string(const char *value, char *out, size_t out_size,
                        const char *field, char *error, size_t error_size) {
  size_t length = strlen(value);
  if (length >= out_size) {
    snprintf(error, error_size, "%s is too long", field);
    return false;
  }
  memcpy(out, value, length + 1);
  return true;
}

static bool value_in(const char *value, const char *const *choices,
                     size_t count) {
  for (size_t i = 0; i < count; i++)
    if (strcmp(value, choices[i]) == 0)
      return true;
  return false;
}

static bool starts_with(const char *value, const char *prefix) {
  return strncmp(value, prefix, strlen(prefix)) == 0;
}

/** HTTPS, plus loopback HTTP so the test suite can use a local server. */
static bool url_allowed(const char *url) {
  if (starts_with(url, "https://"))
    return true;
  if (!starts_with(url, "http://"))
    return false;
  const char *host = url + 7;
  const char *end = host;
  if (*host == '[') {
    const char *close = strchr(host, ']');
    if (!close)
      return false;
    end = close + 1;
  } else {
    while (*end && *end != ':' && *end != '/' && *end != '?' && *end != '#')
      end++;
  }
  size_t length = (size_t)(end - host);
  static const char *const loopback[] = {"localhost", "127.0.0.1", "[::1]"};
  for (size_t i = 0; i < sizeof(loopback) / sizeof(loopback[0]); i++) {
    if (strlen(loopback[i]) == length) {
      size_t j = 0;
      while (j < length &&
             tolower((unsigned char)host[j]) ==
                 tolower((unsigned char)loopback[i][j]))
        j++;
      if (j == length)
        return true;
    }
  }
  return false;
}

/** Reject unknown fields so an old client cannot silently ignore semantics. */
static bool only_fields(const cJSON *object, const char *const *allowed,
                        size_t count, const char *where, char *error,
                        size_t error_size) {
  for (const cJSON *item = object->child; item; item = item->next) {
    if (!item->string) {
      snprintf(error, error_size, "%s has an unnamed field", where);
      return false;
    }
    if (!value_in(item->string, allowed, count)) {
      snprintf(error, error_size, "%s has unknown field '%s'", where,
               item->string);
      return false;
    }
  }
  return true;
}

static bool read_string(const cJSON *object, const char *key, const char *where,
                        char *out, size_t out_size, char *error,
                        size_t error_size) {
  cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
  if (!cJSON_IsString(item) || !item->valuestring) {
    snprintf(error, error_size, "%s.%s must be a string", where, key);
    return false;
  }
  char field[64];
  snprintf(field, sizeof(field), "%s.%s", where, key);
  return copy_string(item->valuestring, out, out_size, field, error,
                     error_size);
}

static bool date_time_valid(const char *value) {
  /* The manifest schema uses RFC 3339. Validate the shape without time zones
   * that need a calendar: YYYY-MM-DDTHH:MM:SS[.fff](Z|±HH:MM). */
  size_t length = strlen(value);
  if (length < 20 || length >= 40)
    return false;
  for (size_t i = 0; i < 19; i++) {
    if (i == 4 || i == 7)
      continue;
    if (i == 10) {
      if (value[i] != 'T' && value[i] != 't')
        return false;
      continue;
    }
    if (i == 13 || i == 16) {
      if (value[i] != ':')
        return false;
      continue;
    }
    if (!isdigit((unsigned char)value[i]))
      return false;
  }
  const char *tail = value + 19;
  if (*tail == '.') {
    tail++;
    size_t digits = 0;
    while (isdigit((unsigned char)*tail)) {
      tail++;
      digits++;
    }
    if (digits == 0)
      return false;
  }
  if (*tail == 'Z' || *tail == 'z')
    return tail[1] == '\0';
  if ((*tail == '+' || *tail == '-') && strlen(tail) == 6)
    return isdigit((unsigned char)tail[1]) && isdigit((unsigned char)tail[2]) &&
           tail[3] == ':' && isdigit((unsigned char)tail[4]) &&
           isdigit((unsigned char)tail[5]);
  return false;
}

static bool sha256_valid(const char *value) {
  if (strlen(value) != 64)
    return false;
  for (size_t i = 0; i < 64; i++)
    if (!((value[i] >= '0' && value[i] <= '9') ||
          (value[i] >= 'a' && value[i] <= 'f')))
      return false;
  return true;
}

static bool setup_matches(const CdmUpdateAsset *asset, const char *version) {
  if (strcmp(asset->os, "windows") || strcmp(asset->arch, "x86_64"))
    return false;
  char encoded[CDM_UPDATE_VERSION_MAX + 2];
  size_t length = 0;
  for (const char *c = version; *c; ++c) {
    if (*c == '+') {
      memcpy(encoded + length, "%2B", 3);
      length += 3;
    } else {
      encoded[length++] = *c;
    }
  }
  encoded[length] = '\0';
  char filename[CDM_UPDATE_VERSION_MAX + 40];
  snprintf(filename, sizeof(filename), "/cdm-%s-windows-x86_64-setup.exe", encoded);
  const char *basename = strrchr(asset->url, '/');
  return basename && !strpbrk(asset->url, "?#") && strcmp(basename, filename) == 0;
}

static bool parse_asset(const cJSON *asset, CdmUpdateAsset *out, size_t index,
                        const char *version,
                        char *error, size_t error_size) {
  static const char *const allowed[] = {"os",     "arch", "format",
                                        "url",    "size", "sha256",
                                        "signature"};
  static const char *const os_values[] = {"linux", "macos", "windows"};
  static const char *const arch_values[] = {"x86_64", "aarch64", "armv7l",
                                            "i686", "universal"};
  static const char *const format_values[] = {
      "deb", "rpm", "pacman", "appimage", "tarball", "zip", "msi", "dmg", "setup"};
  char where[64];
  snprintf(where, sizeof(where), "assets[%zu]", index);

  if (!cJSON_IsObject(asset)) {
    snprintf(error, error_size, "%s must be an object", where);
    return false;
  }
  if (!only_fields(asset, allowed, sizeof(allowed) / sizeof(allowed[0]),
                   where, error, error_size))
    return false;

  CdmUpdateAsset parsed = {0};
  if (!read_string(asset, "os", where, parsed.os, sizeof(parsed.os), error,
                   error_size) ||
      !value_in(parsed.os, os_values, sizeof(os_values) / sizeof(os_values[0]))) {
    if (error[0] == '\0')
      snprintf(error, error_size, "%s.os is not supported", where);
    return false;
  }
  if (!read_string(asset, "arch", where, parsed.arch, sizeof(parsed.arch),
                   error, error_size) ||
      !value_in(parsed.arch, arch_values,
                sizeof(arch_values) / sizeof(arch_values[0]))) {
    if (error[0] == '\0')
      snprintf(error, error_size, "%s.arch is not supported", where);
    return false;
  }
  if (!read_string(asset, "format", where, parsed.format,
                   sizeof(parsed.format), error, error_size) ||
      !value_in(parsed.format, format_values,
                sizeof(format_values) / sizeof(format_values[0]))) {
    if (error[0] == '\0')
      snprintf(error, error_size, "%s.format is not supported", where);
    return false;
  }
  if (!read_string(asset, "url", where, parsed.url, sizeof(parsed.url), error,
                   error_size) ||
      !url_allowed(parsed.url)) {
    if (error[0] == '\0')
      snprintf(error, error_size,
               "%s.url must use https (loopback http is allowed)", where);
    return false;
  }
  if (!read_string(asset, "sha256", where, parsed.sha256,
                   sizeof(parsed.sha256), error, error_size) ||
      !sha256_valid(parsed.sha256)) {
    if (error[0] == '\0')
      snprintf(error, error_size, "%s.sha256 must be 64 lowercase hex digits",
               where);
    return false;
  }
  if (strcmp(parsed.format, "setup") == 0 && !setup_matches(&parsed, version)) {
    snprintf(error, error_size, "%s must name the Windows x64 setup EXE for this release", where);
    return false;
  }

  cJSON *size = cJSON_GetObjectItemCaseSensitive(asset, "size");
  if (!cJSON_IsNumber(size) || size->valuedouble < 1 ||
      size->valuedouble > 9007199254740991.0 ||
      size->valuedouble != (double)(unsigned long long)size->valuedouble) {
    snprintf(error, error_size, "%s.size must be a positive whole number",
             where);
    return false;
  }
  parsed.size = (unsigned long long)size->valuedouble;

  cJSON *signature = cJSON_GetObjectItemCaseSensitive(asset, "signature");
  if (signature) {
    if (!cJSON_IsString(signature) || !signature->valuestring ||
        signature->valuestring[0] == '\0') {
      snprintf(error, error_size, "%s.signature must be a non-empty string",
               where);
      return false;
    }
    if (strlen(signature->valuestring) >= sizeof(parsed.signature)) {
      snprintf(error, error_size, "%s.signature is too long", where);
      return false;
    }
    strcpy(parsed.signature, signature->valuestring);
  }

  *out = parsed;
  return true;
}

bool cdm_update_manifest_parse(const char *json, size_t length,
                               CdmUpdateManifest *out, char *error,
                               size_t error_size) {
  if (out)
    memset(out, 0, sizeof(*out));
  if (error && error_size)
    error[0] = '\0';
  if (!out || !json || length == 0) {
    snprintf(error, error_size, "manifest is empty");
    return false;
  }
  if (length > CDM_UPDATE_MANIFEST_MAX_BYTES) {
    snprintf(error, error_size, "manifest is larger than %d bytes",
             CDM_UPDATE_MANIFEST_MAX_BYTES);
    return false;
  }

  char *copy = malloc(length + 1);
  if (!copy) {
    snprintf(error, error_size, "out of memory");
    return false;
  }
  memcpy(copy, json, length);
  copy[length] = '\0';
  cJSON *root = cJSON_ParseWithLength(copy, length + 1);
  free(copy);
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    snprintf(error, error_size, "manifest is not valid JSON");
    return false;
  }

  static const char *const allowed[] = {
      "schema",     "channel",       "version", "tag",
      "released_at", "min_supported", "rollout", "kill_switch",
      "notes_url",  "assets"};
  if (!only_fields(root, allowed, sizeof(allowed) / sizeof(allowed[0]), "$",
                   error, error_size))
    goto invalid;

  cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema");
  if (!cJSON_IsNumber(schema) || schema->valuedouble != 1) {
    snprintf(error, error_size, "unsupported manifest schema");
    goto invalid;
  }

  CdmUpdateManifest parsed = {0};
  parsed.schema = 1;

  if (!read_string(root, "channel", "$", parsed.channel,
                   sizeof(parsed.channel), error, error_size))
    goto invalid;
  if (strcmp(parsed.channel, "stable") != 0 &&
      strcmp(parsed.channel, "rc") != 0) {
    snprintf(error, error_size, "$.channel must be stable or rc");
    goto invalid;
  }

  if (!read_string(root, "version", "$", parsed.version,
                   sizeof(parsed.version), error, error_size) ||
      !cdm_semver_valid(parsed.version)) {
    if (error[0] == '\0')
      snprintf(error, error_size, "$.version is not SemVer");
    goto invalid;
  }
  if (!read_string(root, "tag", "$", parsed.tag, sizeof(parsed.tag), error,
                   error_size) ||
      parsed.tag[0] != 'v' || !cdm_semver_valid(parsed.tag + 1)) {
    if (error[0] == '\0')
      snprintf(error, error_size, "$.tag must look like v1.2.3");
    goto invalid;
  }
  if (!read_string(root, "min_supported", "$", parsed.min_supported,
                   sizeof(parsed.min_supported), error, error_size) ||
      !cdm_semver_valid(parsed.min_supported)) {
    if (error[0] == '\0')
      snprintf(error, error_size, "$.min_supported is not SemVer");
    goto invalid;
  }
  if (!read_string(root, "released_at", "$", parsed.released_at,
                   sizeof(parsed.released_at), error, error_size) ||
      !date_time_valid(parsed.released_at)) {
    if (error[0] == '\0')
      snprintf(error, error_size, "$.released_at is not an RFC 3339 date-time");
    goto invalid;
  }
  if (!read_string(root, "notes_url", "$", parsed.notes_url,
                   sizeof(parsed.notes_url), error, error_size) ||
      !starts_with(parsed.notes_url, "https://")) {
    if (error[0] == '\0')
      snprintf(error, error_size, "$.notes_url must use https");
    goto invalid;
  }

  cJSON *rollout = cJSON_GetObjectItemCaseSensitive(root, "rollout");
  if (!cJSON_IsNumber(rollout) || rollout->valuedouble < 0 ||
      rollout->valuedouble > 100 ||
      rollout->valuedouble != (double)(int)rollout->valuedouble) {
    snprintf(error, error_size, "$.rollout must be an integer from 0 to 100");
    goto invalid;
  }
  parsed.rollout = (int)rollout->valuedouble;

  cJSON *kill_switch = cJSON_GetObjectItemCaseSensitive(root, "kill_switch");
  if (kill_switch) {
    if (!cJSON_IsBool(kill_switch)) {
      snprintf(error, error_size, "$.kill_switch must be a boolean");
      goto invalid;
    }
    parsed.kill_switch = cJSON_IsTrue(kill_switch);
  }

  cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
  if (!cJSON_IsArray(assets) || cJSON_GetArraySize(assets) < 1 ||
      cJSON_GetArraySize(assets) > CDM_UPDATE_MANIFEST_MAX_ASSETS) {
    snprintf(error, error_size, "$.assets must contain 1-%d entries",
             CDM_UPDATE_MANIFEST_MAX_ASSETS);
    goto invalid;
  }

  size_t index = 0;
  cJSON *asset = NULL;
  cJSON_ArrayForEach(asset, assets) {
    if (!parse_asset(asset, &parsed.assets[index], index, parsed.version, error, error_size))
      goto invalid;
    index++;
  }
  parsed.asset_count = index;

  *out = parsed;
  cJSON_Delete(root);
  return true;

invalid:
  cJSON_Delete(root);
  return false;
}

const CdmUpdateAsset *cdm_update_manifest_find_asset(
    const CdmUpdateManifest *manifest, const char *os, const char *arch) {
  if (!manifest || !os || !arch)
    return NULL;
  for (size_t i = 0; i < manifest->asset_count; i++) {
    if (strcmp(manifest->assets[i].os, os) == 0 &&
        strcmp(manifest->assets[i].arch, arch) == 0)
      return &manifest->assets[i];
  }
  return NULL;
}

static const CdmUpdateAsset *find_format(const CdmUpdateManifest *manifest,
                                         const char *os, const char *arch,
                                         const char *const *formats) {
  if (!formats || !formats[0]) {
    return cdm_update_manifest_find_asset(manifest, os, arch);
  }
  for (size_t format = 0; formats[format]; format++) {
    for (size_t i = 0; i < manifest->asset_count; i++) {
      if (strcmp(manifest->assets[i].os, os) == 0 &&
          strcmp(manifest->assets[i].arch, arch) == 0 &&
          strcmp(manifest->assets[i].format, formats[format]) == 0)
        return &manifest->assets[i];
    }
  }
  return NULL;
}

const CdmUpdateAsset *cdm_update_manifest_select_asset(
    const CdmUpdateManifest *manifest, const char *os, const char *arch,
    const char *const *formats) {
  if (!manifest || !os || !arch)
    return NULL;
  const CdmUpdateAsset *asset = find_format(manifest, os, arch, formats);
  if (asset)
    return asset;
  /* A universal build is a valid fallback for any architecture on that OS. */
  if (strcmp(arch, "universal") != 0)
    return find_format(manifest, os, "universal", formats);
  return NULL;
}
