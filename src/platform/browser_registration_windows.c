// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "browser_registration_windows.h"

#define WIN32_LEAN_AND_MEAN
#include "file_io.h"
#include "file_io_windows.h"
#include "../vendor/cJSON.h"
#ifndef CDM_MSI_CUSTOM_ACTION
#include "paths.h"
#include "spawn.h"
#endif

#include <sddl.h>
#include <stdlib.h>
#include <string.h>

#define HOST_KEY L"\\NativeMessagingHosts\\org.cdm.browser"
#define HOST_MANIFEST "org.cdm.browser.json"
#define HOST_EXE "cdm_native_host.exe"

typedef struct {
  const char *flag;
  const wchar_t *key;
} BrowserRegistration;

static const BrowserRegistration browsers[] = {
    {"--chrome", L"Software\\Google\\Chrome" HOST_KEY},
    {"--chromium", L"Software\\Chromium" HOST_KEY},
    {"--firefox", L"Software\\Mozilla" HOST_KEY},
    {"--edge", L"Software\\Microsoft\\Edge" HOST_KEY},
};

#ifndef CDM_MSI_CUSTOM_ACTION
static const BrowserRegistration *find_browser(const char *flag) {
  for (size_t i = 0; i < _countof(browsers); ++i)
    if (strcmp(flag, browsers[i].flag) == 0)
      return &browsers[i];
  return NULL;
}

bool browser_registration_windows_supported(const char *browser) {
  return find_browser(browser) != NULL;
}
#endif

/* HKCU\Software is shared between WOW64 views. Serialize file and registry
 * updates for this user across sessions and different config overrides. */
static HANDLE lock_registration(void) {
  HANDLE token;
  if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token) &&
      (GetLastError() != ERROR_NO_TOKEN ||
       !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)))
    return NULL;
  union {
    TOKEN_USER user;
    unsigned char bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
  } identity;
  DWORD size;
  bool ok = GetTokenInformation(token, TokenUser, &identity, sizeof(identity), &size);
  CloseHandle(token);
  wchar_t *sid = NULL;
  if (!ok || !ConvertSidToStringSidW(identity.user.User.Sid, &sid))
    return NULL;
  wchar_t name[256];
  swprintf(name, _countof(name), L"Global\\cdm-browser-registration-%ls", sid);
  LocalFree(sid);
  HANDLE mutex = CreateMutexW(NULL, FALSE, name);
  if (mutex) {
    DWORD wait = WaitForSingleObject(mutex, 5000);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED)
      return mutex;
    CloseHandle(mutex);
  }
  return NULL;
}

static LSTATUS registry_root(HKEY *root) {
  LSTATUS status = RegOpenCurrentUser(KEY_READ, root);
  if (status != ERROR_SUCCESS)
    return status;
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  /* Fixtures use a unique subtree with real registry calls and both views. */
  wchar_t id[33];
  DWORD length = GetEnvironmentVariableW(L"CDM_TEST_BROWSER_REGISTRY", id,
                                         _countof(id));
  if (!length && GetLastError() == ERROR_ENVVAR_NOT_FOUND)
    return ERROR_SUCCESS;
  if (length != 32 || wcsspn(id, L"0123456789abcdef") != 32) {
    fprintf(stderr, "Invalid browser registration fixture ID.\n");
    RegCloseKey(*root);
    *root = NULL;
    return ERROR_INVALID_PARAMETER;
  }
  wchar_t key[96];
  swprintf(key, _countof(key), L"Software\\cdm\\BrowserRegistrationTests\\%ls", id);
  HKEY fixture = NULL;
  status = RegOpenKeyExW(*root, key, 0, KEY_READ | KEY_WRITE, &fixture);
  RegCloseKey(*root);
  *root = fixture;
  return status;
#else
  return ERROR_SUCCESS;
#endif
}

static bool missing_path(DWORD error) {
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool browser_registration_windows_owns_manifest(const char *json,
                                                 const wchar_t *expected_host) {
  cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
  if (!root)
    return false;
  const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
  const cJSON *host = cJSON_GetObjectItemCaseSensitive(root, "path");
  const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
  const cJSON *desc = cJSON_GetObjectItemCaseSensitive(root, "description");
  bool ours = cJSON_IsString(name) && strcmp(name->valuestring, "org.cdm.browser") == 0 &&
              cJSON_IsString(type) && strcmp(type->valuestring, "stdio") == 0 &&
              cJSON_IsString(desc) &&
              strcmp(desc->valuestring, "Core Download Manager browser host") == 0 &&
              cJSON_IsString(host);
  if (ours && expected_host) {
    wchar_t wide[4096];
    ours = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host->valuestring,
                               -1, wide, _countof(wide)) &&
           CompareStringOrdinal(wide, -1, expected_host, -1, TRUE) == CSTR_EQUAL;
  } else if (ours) {
    const char *base = strrchr(host->valuestring, '\\');
    ours = base && strcmp(base + 1, HOST_EXE) == 0;
  }
  cJSON_Delete(root);
  return ours;
}

static bool registration_manifest(const BrowserRegistration *browser,
                                  const wchar_t *path, DWORD bytes) {
  if (bytes < 4 * sizeof(*path) || bytes % sizeof(*path) ||
      path[bytes / sizeof(*path) - 1] != L'\0' ||
      wcslen(path) + 1 != bytes / sizeof(*path) ||
      path[1] != L':' || path[2] != L'\\')
    return false;

  /* The registry can record a custom config directory. Require the layout
   * the browser adapter writes and a fully qualified, normalized path. */
  wchar_t suffix[96], full[4096];
  swprintf(suffix, _countof(suffix), L"\\browser\\%hs\\org.cdm.browser.json",
           browser->flag + 2);
  size_t length = wcslen(path), suffix_length = wcslen(suffix);
  DWORD full_length = GetFullPathNameW(path, _countof(full), full, NULL);
  return length > suffix_length && full_length == length &&
         wcscmp(path, full) == 0 &&
         CompareStringOrdinal(path + length - suffix_length, -1, suffix, -1, TRUE) ==
             CSTR_EQUAL;
}

static LSTATUS remove_installed_registration(HKEY key, const BrowserRegistration *browser,
                                             const wchar_t *host) {
  wchar_t path[4096];
  DWORD bytes = sizeof(path), type;
  LSTATUS status = RegQueryValueExW(key, NULL, NULL, &type, (BYTE *)path, &bytes);
  if (status == ERROR_MORE_DATA || status == ERROR_FILE_NOT_FOUND)
    return ERROR_SUCCESS;
  if (status != ERROR_SUCCESS)
    return status;
  if (type != REG_SZ || !registration_manifest(browser, path, bytes))
    return ERROR_SUCCESS;

  HANDLE file = CreateFileW(path, GENERIC_READ | DELETE, FILE_SHARE_READ, NULL,
                            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (file == INVALID_HANDLE_VALUE) {
    DWORD error = GetLastError();
    return missing_path(error) ? ERROR_SUCCESS : (LSTATUS)error;
  }

  BY_HANDLE_FILE_INFORMATION info;
  char json[32769];
  DWORD read = 0;
  if (!GetFileInformationByHandle(file, &info)) {
    status = GetLastError();
  } else if (!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
             !info.nFileSizeHigh && info.nFileSizeLow < sizeof(json)) {
    if (!ReadFile(file, json, info.nFileSizeLow, &read, NULL)) {
      status = GetLastError();
    } else if (read == info.nFileSizeLow && !memchr(json, '\0', read)) {
      json[read] = '\0';
      if (browser_registration_windows_owns_manifest(json, host)) {
        wchar_t current[4096];
        DWORD current_bytes = sizeof(current);
        status = RegQueryValueExW(key, NULL, NULL, &type, (BYTE *)current, &current_bytes);
        if (status == ERROR_SUCCESS && type == REG_SZ && current_bytes == bytes &&
            memcmp(path, current, bytes) == 0) {
          FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
          if (SetFileInformationByHandle(file, FileDispositionInfo,
                                         &disposition, sizeof(disposition)))
            status = RegDeleteValueW(key, NULL);
          else
            status = GetLastError();
        }
      }
    }
  }
  CloseHandle(file);
  return status == ERROR_FILE_NOT_FOUND || status == ERROR_MORE_DATA ? ERROR_SUCCESS : status;
}

int browser_registration_windows_remove_install(const wchar_t *host) {
  HANDLE mutex = lock_registration();
  if (!mutex)
    return 1;
  HKEY root = NULL;
  LSTATUS status = registry_root(&root);
  int result = status == ERROR_SUCCESS ? 0 : 1;
  if (root) {
    for (size_t i = 0; i < _countof(browsers); ++i) {
      HKEY key;
      status = RegOpenKeyExW(root, browsers[i].key, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
      if (status == ERROR_SUCCESS) {
        status = remove_installed_registration(key, &browsers[i], host);
        RegCloseKey(key);
      }
      if (status != ERROR_SUCCESS && !missing_path(status))
        result = 1;
    }
    RegCloseKey(root);
  }
  ReleaseMutex(mutex);
  CloseHandle(mutex);
  return result;
}

#ifndef CDM_MSI_CUSTOM_ACTION
static bool sibling_host(char *path, size_t capacity) {
  get_self_exe_path(path, capacity);
  char *name = strrchr(path, '\\');
  if (!name || (size_t)(name + 1 - path) + sizeof(HOST_EXE) > capacity)
    return false;
  memcpy(name + 1, HOST_EXE, sizeof(HOST_EXE));
  wchar_t *wide = file_wide_path(path);
  DWORD type;
  bool exists = wide && GetBinaryTypeW(wide, &type) &&
                (type == SCS_32BIT_BINARY || type == SCS_64BIT_BINARY);
  free(wide);
  return exists;
}

int browser_registration_windows_apply(
    const char *browser, const char *id,
    bool (*write_manifest)(const char *, const char *, const char *, const char *),
    bool (*owns_manifest)(const char *)) {
  const BrowserRegistration *registration = find_browser(browser);
  if (!registration)
    return 1;
  char host[4096];
  if (id && !sibling_host(host, sizeof(host))) {
    fprintf(stderr, "cdm_native_host.exe must be executable beside cdm.exe.\n");
    return 1;
  }

  char config[4096], path[4096], directory[4096], manifest[4096];
  cdm_path_dir(CDM_PATH_CONFIG, config, sizeof(config));
  int length = snprintf(path, sizeof(path), "%s\\browser\\%s", config, browser + 2);
  if (!config[0] || length < 0 || (size_t)length >= sizeof(path) ||
      !file_absolute_path(path, directory, sizeof(directory))) {
    fprintf(stderr, "Could not locate the cdm browser manifest directory.\n");
    return 1;
  }
  length = snprintf(manifest, sizeof(manifest), "%s\\%s", directory, HOST_MANIFEST);
  if (length < 0 || (size_t)length >= sizeof(manifest))
    return 1;
  wchar_t *wide = file_wide_path(manifest);
  if (!wide)
    return 1;
  HANDLE mutex = lock_registration();
  if (!mutex) {
    fprintf(stderr, "Could not lock the cdm browser registration.\n");
    free(wide);
    return 1;
  }

  int result = 1;
  HKEY root = NULL, key = NULL;
  LSTATUS status = registry_root(&root);
  if (status != ERROR_SUCCESS)
    goto registry_error;
  status = RegOpenKeyExW(root, registration->key, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
  if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND)
    goto registry_error;

  wchar_t existing[4096];
  DWORD size = sizeof(existing);
  DWORD type = 0;
  DWORD expected_size = (DWORD)((wcslen(wide) + 1) * sizeof(*wide));
  status = key ? RegQueryValueExW(key, NULL, NULL, &type, (BYTE *)existing, &size)
               : ERROR_FILE_NOT_FOUND;
  bool registered = status == ERROR_SUCCESS;
  if (status == ERROR_MORE_DATA ||
      (registered && (type != REG_SZ || size != expected_size ||
                      memcmp(existing, wide, size) != 0))) {
    fprintf(stderr, "Refusing to change an unrecognized %s registry value.\n", browser);
    goto done;
  }
  if (!registered && status != ERROR_FILE_NOT_FOUND)
    goto registry_error;

  DWORD attrs = GetFileAttributesW(wide);
  bool manifest_exists = attrs != INVALID_FILE_ATTRIBUTES;
  if (!manifest_exists && !missing_path(GetLastError())) {
    fprintf(stderr, "Could not inspect the %s browser manifest.\n", browser);
    goto done;
  }
  if (manifest_exists && !owns_manifest(manifest)) {
    fprintf(stderr, "Refusing to change an unrecognized manifest: %s\n", manifest);
    goto done;
  }
  if (id) {
    if (file_ensure_directory(directory) != 0 ||
        !write_manifest(manifest, host, browser, id)) {
      fprintf(stderr, "Could not write browser manifest: %s\n", manifest);
      goto done;
    }
    /* An existing value already points to the atomically replaced file. */
    if (!registered) {
      if (!key)
        status = RegCreateKeyExW(root, registration->key, 0, NULL, 0,
                                 KEY_SET_VALUE, NULL, &key, NULL);
      else
        status = ERROR_SUCCESS;
      if (status == ERROR_SUCCESS)
        status = RegSetValueExW(key, NULL, 0, REG_SZ, (const BYTE *)wide, expected_size);
      if (status != ERROR_SUCCESS) {
        if (!manifest_exists)
          DeleteFileW(wide);
        goto registry_error;
      }
    }
    printf("Registered org.cdm.browser in %s\n", manifest);
  } else {
    /* Keep the key and its other values, including any unrelated subkeys. */
    if (registered && (status = RegDeleteValueW(key, NULL)) != ERROR_SUCCESS)
      goto registry_error;
    if (manifest_exists && !DeleteFileW(wide) && !missing_path(GetLastError())) {
      fprintf(stderr, "Could not remove browser manifest: %s\n", manifest);
      goto done;
    }
    printf(registered || manifest_exists ? "Removed %s\n"
                                         : "No cdm manifest found at %s.\n", manifest);
  }
  result = 0;
  goto done;

registry_error:
  fprintf(stderr, "Could not update the %s browser registry entry (Windows error %ld).\n",
          browser, (long)status);
done:
  if (key)
    RegCloseKey(key);
  if (root)
    RegCloseKey(root);
  ReleaseMutex(mutex);
  CloseHandle(mutex);
  free(wide);
  return result;
}
#endif
