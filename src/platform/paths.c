// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "paths.h"

#include "file_io.h"
#include "spawn.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

/* Linux follows XDG. macOS and Windows use their native user directories. */

#ifdef _WIN32
static bool windows_env_dir(const wchar_t *name, char *out, size_t out_size) {
  DWORD capacity = GetEnvironmentVariableW(name, NULL, 0);
  if (capacity < 4 || capacity > 32768)
    return false;
  wchar_t *value = malloc((size_t)capacity * sizeof(*value));
  if (!value)
    return false;
  DWORD length = GetEnvironmentVariableW(name, value, capacity);
  bool ok = length >= 3 && length < capacity &&
            ((value[0] >= L'A' && value[0] <= L'Z') ||
             (value[0] >= L'a' && value[0] <= L'z')) &&
            value[1] == L':' && (value[2] == L'\\' || value[2] == L'/');
  if (ok) {
    while (length > 3 && (value[length - 1] == L'\\' ||
                         value[length - 1] == L'/'))
      value[--length] = L'\0';
    for (DWORD i = 2; i < length; ++i)
      if (value[i] == L'/')
        value[i] = L'\\';
    ok = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, out,
                             out_size > INT_MAX ? INT_MAX : (int)out_size,
                             NULL, NULL) != 0;
  }
  free(value);
  return ok;
}
#else
static const char *home_dir(void) {
  const char *home = getenv("HOME");
  return home && home[0] ? home : ".";
}

/** Return an absolute environment override, or NULL. */
static const char *env_dir(const char *name) {
  const char *value = getenv(name);
  if (!value)
    return NULL;
  return value[0] == '/' ? value : NULL;
}
#endif

/**
 * A `cdm.portable` marker next to the executable keeps config/data beside it.
 * Environment overrides still win so a portable install can be redirected.
 */
static bool portable_root(char *out, size_t out_size) {
  char executable[1024];
  get_self_exe_path(executable, sizeof(executable));
#ifdef _WIN32
  char *slash = strrchr(executable, '\\');
  if (!slash)
    slash = strrchr(executable, '/');
  if (!slash)
    return false;
  *slash = '\0';
  char marker[1200];
  snprintf(marker, sizeof(marker), "%s\\cdm.portable", executable);
  if (!file_path_exists(marker))
    return false;
  snprintf(out, out_size, "%s\\cdm-portable", executable);
#else
  char *slash = strrchr(executable, '/');
  if (!slash)
    return false;
  *slash = '\0';
  char marker[1200];
  snprintf(marker, sizeof(marker), "%s/cdm.portable", executable);
  if (access(marker, F_OK) != 0)
    return false;
  snprintf(out, out_size, "%s/cdm-portable", executable);
#endif
  return true;
}

void cdm_path_dir(CdmPathKind kind, char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  out[0] = '\0';

#ifdef _WIN32
  static const wchar_t *const overrides[] = {
      L"CDM_CONFIG_HOME", L"CDM_DATA_HOME", L"CDM_CACHE_HOME", L"CDM_STATE_HOME"};
  if (windows_env_dir(overrides[kind], out, out_size))
    return;
#else
  const char *override = env_dir(kind == CDM_PATH_CONFIG   ? "CDM_CONFIG_HOME"
                                 : kind == CDM_PATH_DATA   ? "CDM_DATA_HOME"
                                 : kind == CDM_PATH_CACHE  ? "CDM_CACHE_HOME"
                                                          : "CDM_STATE_HOME");
  if (override) {
    snprintf(out, out_size, "%s", override);
    return;
  }
#endif

  static const char *const names[] = {"config", "data", "cache", "state"};
  char root[1024];
#ifdef _WIN32
  if (portable_root(root, sizeof(root))) {
    snprintf(out, out_size, "%s\\%s", root, names[kind]);
    return;
  }
  bool local = kind == CDM_PATH_DATA || kind == CDM_PATH_CACHE;
  if ((local && windows_env_dir(L"LOCALAPPDATA", root, sizeof(root))) ||
      windows_env_dir(L"APPDATA", root, sizeof(root)) ||
      windows_env_dir(L"USERPROFILE", root, sizeof(root)))
    snprintf(out, out_size, "%s\\cdm", root);
  return;
#else
  if (portable_root(root, sizeof(root))) {
    snprintf(out, out_size, "%s/%s", root, names[kind]);
    return;
  }
#ifdef __APPLE__
  if (kind == CDM_PATH_CACHE)
    snprintf(out, out_size, "%s/Library/Caches/cdm", home_dir());
  else if (kind == CDM_PATH_STATE)
    snprintf(out, out_size, "%s/Library/Logs/cdm", home_dir());
  else
    snprintf(out, out_size, "%s/Library/Application Support/cdm", home_dir());
  return;
#else
  const char *xdg = env_dir(kind == CDM_PATH_CONFIG   ? "XDG_CONFIG_HOME"
                            : kind == CDM_PATH_DATA   ? "XDG_DATA_HOME"
                            : kind == CDM_PATH_CACHE  ? "XDG_CACHE_HOME"
                                                      : "XDG_STATE_HOME");
  if (xdg) {
    snprintf(out, out_size, "%s/cdm", xdg);
    return;
  }

  static const char *const fallbacks[] = {
      ".config", ".local/share", ".cache", ".local/state"};
  snprintf(out, out_size, "%s/%s/cdm", home_dir(), fallbacks[kind]);
#endif
#endif
}

static void state_file(CdmPathKind kind, const char *name, char *out,
                       size_t out_size) {
  char directory[1024];
  cdm_path_dir(kind, directory, sizeof(directory));
  if (!directory[0]) {
    if (out_size)
      out[0] = '\0';
    return;
  }
#ifdef _WIN32
  const char *separator = directory[strlen(directory) - 1] == '\\' ? "" : "\\";
#else
  const char *separator = "/";
#endif
  int length = snprintf(out, out_size, "%s%s%s", directory, separator,
                        name ? name : "");
  if (out_size && (length < 0 || (size_t)length >= out_size))
    out[0] = '\0';
}

void cdm_path_config_file(char *out, size_t out_size) {
  state_file(CDM_PATH_CONFIG, "config.toml", out, out_size);
}

void cdm_path_legacy_config_file(char *out, size_t out_size) {
#ifndef _WIN32
  snprintf(out, out_size, "%s/.local/share/cdm/config.toml", home_dir());
#else
  char home[1024];
  if (windows_env_dir(L"USERPROFILE", home, sizeof(home)))
    snprintf(out, out_size, "%s\\AppData\\Roaming\\cdm\\config.toml", home);
  else if (out_size)
    out[0] = '\0';
#endif
}

void cdm_path_data_file(const char *name, char *out, size_t out_size) {
  state_file(CDM_PATH_DATA, name, out, out_size);
}

void cdm_path_state_file(const char *name, char *out, size_t out_size) {
  state_file(CDM_PATH_STATE, name, out, out_size);
}

#ifdef _WIN32
void cdm_path_windows_download_dir(char *out, size_t out_size) {
  if (windows_env_dir(L"DOWNLOADMGR_ROOT", out, out_size))
    return;
  char home[1024];
  if (windows_env_dir(L"USERPROFILE", home, sizeof(home)))
    snprintf(out, out_size, "%s\\Downloads", home);
  else if (out_size)
    out[0] = '\0';
}

bool cdm_path_windows_download_dir_allowed(const char *path) {
  char root[1024];
  if (!windows_env_dir(L"DOWNLOADMGR_ROOT", root, sizeof(root)) &&
      !windows_env_dir(L"USERPROFILE", root, sizeof(root)))
    return false;
  char resolved_root[1024], resolved_path[1024];
  if (!file_resolve_existing(root, resolved_root, sizeof(resolved_root)) ||
      !file_resolve_existing(path, resolved_path, sizeof(resolved_path)))
    return false;
  wchar_t wide_root[1024], wide_path[1024];
  int root_length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                        resolved_root, -1, wide_root, _countof(wide_root));
  int path_length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                        resolved_path, -1, wide_path, _countof(wide_path));
  if (root_length <= 1 || path_length < root_length)
    return false;
  int prefix = root_length - 1;
  return (wide_root[prefix - 1] == L'\\' || wide_path[prefix] == L'\\' ||
          wide_path[prefix] == L'\0') &&
         CompareStringOrdinal(wide_root, prefix, wide_path, prefix, TRUE) == CSTR_EQUAL &&
         file_ensure_directory(resolved_path) == 0;
}
#endif

void cdm_path_runtime_dir(char *out, size_t out_size) {
#ifdef _WIN32
  if (!out || !out_size)
    return;
  if (windows_env_dir(L"CDM_RUNTIME_DIR", out, out_size) ||
      windows_env_dir(L"XDG_RUNTIME_DIR", out, out_size))
    return;
#else
  const char *runtime = env_dir("CDM_RUNTIME_DIR");
  if (!runtime)
    runtime = env_dir("XDG_RUNTIME_DIR");
  if (runtime) {
    snprintf(out, out_size, "%s", runtime);
    return;
  }
#endif
  cdm_path_dir(CDM_PATH_DATA, out, out_size);
}

/** Create `path` and missing parents with mode 0700. */
static int ensure_owner_only(const char *path) {
#ifdef _WIN32
  return file_ensure_directory(path);
#else
  if (!path || path[0] == '\0')
    return -1;
  char buffer[1024];
  snprintf(buffer, sizeof(buffer), "%s", path);
  size_t length = strlen(buffer);
  for (size_t i = 1; i < length; i++) {
    if (buffer[i] != '/')
      continue;
    buffer[i] = '\0';
    if (mkdir(buffer, 0700) != 0 && errno != EEXIST)
      return -1;
    buffer[i] = '/';
  }
  if (mkdir(buffer, 0700) != 0 && errno != EEXIST)
    return -1;
  return 0;
#endif
}

int cdm_path_ensure(CdmPathKind kind) {
  char directory[1024];
  cdm_path_dir(kind, directory, sizeof(directory));
  return ensure_owner_only(directory);
}

int cdm_path_create(const char *directory) {
  return ensure_owner_only(directory);
}
