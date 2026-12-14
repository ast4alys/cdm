// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "browser_install.h"

#include "../platform/file_io.h"
#ifdef _WIN32
#include "../platform/browser_registration_windows.h"
#else
#include "../platform/spawn.h"
#endif
#include "../vendor/cJSON.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#define HOST_NAME "org.cdm.browser"

#ifndef _WIN32
static const char *manifest_dir(const char *browser) {
  if (strcmp(browser, "--chrome") == 0)
    return "/.config/google-chrome/NativeMessagingHosts";
  if (strcmp(browser, "--chromium") == 0)
    return "/.config/chromium/NativeMessagingHosts";
  if (strcmp(browser, "--firefox") == 0)
    return "/.mozilla/native-messaging-hosts";
  /* Stable Linux paths: Edge's native-messaging docs and KeePassXC's
   * NativeMessageInstaller.cpp (Linux constants for Brave/Vivaldi).
   * https://learn.microsoft.com/en-us/microsoft-edge/extensions/developer-guide/native-messaging
   * https://github.com/keepassxreboot/keepassxc/blob/develop/src/browser/NativeMessageInstaller.cpp
   */
  if (strcmp(browser, "--edge") == 0)
    return "/.config/microsoft-edge/NativeMessagingHosts";
  if (strcmp(browser, "--brave") == 0)
    return "/.config/BraveSoftware/Brave-Browser/NativeMessagingHosts";
  if (strcmp(browser, "--vivaldi") == 0)
    return "/.config/vivaldi/NativeMessagingHosts";
  /* Opera uses Chrome's native-host namespace, not its profile directory.
   * Opera documents the system Chrome path; PassFF documents the user path.
   * https://help.opera.com/en/extensions/message-passing/
   * https://github.com/passff/passff-host#installation
   */
  if (strcmp(browser, "--opera") == 0)
    return "/.config/google-chrome/NativeMessagingHosts";
  return NULL;
}

/* New browser flags require an existing default profile root. Do not create
 * empty browser profiles merely to register a host. */
static const char *required_profile(const char *browser) {
  if (strcmp(browser, "--edge") == 0) return "/.config/microsoft-edge";
  if (strcmp(browser, "--brave") == 0) return "/.config/BraveSoftware/Brave-Browser";
  if (strcmp(browser, "--opera") == 0) return "/.config/opera";
  if (strcmp(browser, "--vivaldi") == 0) return "/.config/vivaldi";
  return NULL;
}

static bool get_manifest_path(const char *browser, char *out, size_t capacity,
                              bool create_directory) {
  const char *suffix = manifest_dir(browser);
  const char *home = getenv("HOME");
  if (!suffix || !home || home[0] != '/')
    return false;
  char dir[1024];
  int length = snprintf(dir, sizeof(dir), "%s%s", home, suffix);
  if (length < 0 || (size_t)length >= sizeof(dir))
    return false;
  if (create_directory && file_ensure_directory(dir) != 0)
    return false;
  length = snprintf(out, capacity, "%s/%s.json", dir, HOST_NAME);
  return length >= 0 && (size_t)length < capacity;
}

static bool get_host_path(char *out, size_t capacity) {
  get_self_exe_path(out, capacity);
  char *base = strrchr(out, '/');
  if (!base || strcmp(base + 1, "cdm") != 0)
    return false;
  if ((size_t)(base + 1 - out) + sizeof("cdm_native_host") > capacity)
    return false;
  strcpy(base + 1, "cdm_native_host");
  return access(out, X_OK) == 0;
}
#endif

static bool valid_chromium_id(const char *id) {
  if (!id || strlen(id) != 32)
    return false;
  for (const char *p = id; *p; p++)
    if (*p < 'a' || *p > 'p')
      return false;
  return true;
}

static bool write_json(FILE *file, void *context) {
  return fputs(context, file) >= 0 && fputc('\n', file) != EOF;
}

static bool write_manifest(const char *path, const char *host_path,
                           const char *browser, const char *id) {
  bool firefox = strcmp(browser, "--firefox") == 0;
  char origin[80];
  if (!firefox)
    snprintf(origin, sizeof(origin), "chrome-extension://%s/", id);

  cJSON *root = cJSON_CreateObject();
  char *json = NULL;
  if (root && cJSON_AddStringToObject(root, "name", HOST_NAME) &&
      cJSON_AddStringToObject(root, "description", "Core Download Manager browser host") &&
      cJSON_AddStringToObject(root, "path", host_path) &&
      cJSON_AddStringToObject(root, "type", "stdio")) {
    cJSON *allowed = cJSON_AddArrayToObject(root, firefox ? "allowed_extensions"
                                                         : "allowed_origins");
    cJSON *entry = cJSON_CreateString(firefox ? id : origin);
    if (allowed && entry && cJSON_AddItemToArray(allowed, entry))
      json = cJSON_Print(root);
    else
      cJSON_Delete(entry);
  }
  cJSON_Delete(root);
  bool ok = json && file_write_replace_stream(path, write_json, json);
  cJSON_free(json);
  return ok;
}

static bool is_our_manifest(const char *path) {
#ifdef _WIN32
  char *contents = file_read_bounded(path, 32768);
  if (!contents)
    return false;
  bool ours = browser_registration_windows_owns_manifest(contents, NULL);
  free(contents);
  return ours;
#else
  FILE *file = fopen(path, "r");
  if (!file)
    return false;
  char contents[8192];
  size_t length = fread(contents, 1, sizeof(contents) - 1, file);
  fclose(file);
  contents[length] = '\0';
  cJSON *root = cJSON_Parse(contents);
  if (!root)
    return false;
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
  const cJSON *host = cJSON_GetObjectItemCaseSensitive(root, "path");
  bool ours = cJSON_IsString(name) && cJSON_IsString(host) &&
              strcmp(name->valuestring, HOST_NAME) == 0;
  if (ours) {
    const char *base = strrchr(host->valuestring, '/');
    ours = base && strcmp(base + 1, "cdm_native_host") == 0;
  }
  cJSON_Delete(root);
  return ours;
#endif
}

int browser_install_main(int argc, char **argv) {
#ifdef _WIN32
  if (argc < 3)
    goto usage;
  if (!browser_registration_windows_supported(argv[2])) {
    fprintf(stderr, "Windows browser registration is unavailable for %s.\n", argv[2]);
    goto usage;
  }
#else
  if (argc < 3 || !manifest_dir(argv[2]))
    goto usage;
#endif
  bool install = strcmp(argv[1], "install") == 0;
  bool uninstall = strcmp(argv[1], "uninstall") == 0;
  if (!install && !uninstall)
    goto usage;
  const char *id = NULL;
  if (install) {
    if (argc != 5 || strcmp(argv[3], "--id") != 0)
      goto usage;
    id = argv[4];
    if (strcmp(argv[2], "--firefox") == 0) {
      if (strcmp(id, "browser@cdm.local") != 0) {
        fprintf(stderr, "Firefox ID must match browser@cdm.local.\n");
        return 1;
      }
    } else if (!valid_chromium_id(id)) {
      fprintf(stderr, "Chromium extension ID must be 32 letters a-p.\n");
      return 1;
    }
  } else if (argc != 3) {
    goto usage;
  }
#ifdef _WIN32
  return browser_registration_windows_apply(argv[2], id, write_manifest,
                                            is_our_manifest);
#else
  const char *profile = required_profile(argv[2]);
  if (install && profile) {
    const char *home = getenv("HOME");
    char directory[1024];
    int length = home && home[0] == '/'
        ? snprintf(directory, sizeof(directory), "%s%s", home, profile) : -1;
    struct stat info;
    if (length < 0 || (size_t)length >= sizeof(directory) ||
        stat(directory, &info) != 0 || !S_ISDIR(info.st_mode)) {
      fprintf(stderr, "Browser config directory is missing for %s; "
                      "start the stable browser once before installing.\n", argv[2]);
      return 1;
    }
  }
  char manifest[1200];
  if (!get_manifest_path(argv[2], manifest, sizeof(manifest), install)) {
    fprintf(stderr, "Could not locate browser manifest directory.\n");
    return 1;
  }
  if (install) {
    if (strcmp(argv[2], "--opera") == 0)
      fprintf(stderr, "Opera shares Chrome's native-host registration; "
                      "this replaces any cdm Chrome registration.\n");
    char host_path[1024];
    if (!get_host_path(host_path, sizeof(host_path))) {
      fprintf(stderr, "cdm_native_host must be executable beside cdm.\n");
      return 1;
    }
    if (!write_manifest(manifest, host_path, argv[2], id)) {
      fprintf(stderr, "Could not write %s: %s\n", manifest, strerror(errno));
      return 1;
    }
    printf("Registered %s in %s\n", HOST_NAME, manifest);
    return 0;
  }
  if (access(manifest, F_OK) != 0) {
    printf("No cdm manifest found for %s.\n", argv[2]);
    return 0;
  }
  if (!is_our_manifest(manifest)) {
    fprintf(stderr, "Refusing to remove an unrecognized manifest: %s\n",
            manifest);
    return 1;
  }
  if (unlink(manifest) != 0) {
    fprintf(stderr, "Could not remove %s: %s\n", manifest, strerror(errno));
    return 1;
  }
  printf("Removed %s\n", manifest);
  return 0;
#endif
usage:
  fprintf(stderr,
#ifdef _WIN32
          "Usage: cdm browser install [--chrome|--chromium|--firefox|--edge] --id ID\n"
          "       cdm browser uninstall [--chrome|--chromium|--firefox|--edge]\n");
#else
          "Usage: cdm browser install [--chrome|--chromium|--firefox|--edge|--brave|--opera|--vivaldi] --id ID\n"
          "       cdm browser uninstall [--chrome|--chromium|--firefox|--edge|--brave|--opera|--vivaldi]\n");
#endif
  return 1;
}
