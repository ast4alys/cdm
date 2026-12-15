// SPDX-License-Identifier: MIT
#include "diskspace.h"
#include "file_io.h"
#include "paths.h"

#define WIN32_LEAN_AND_MEAN
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

static bool get_space(const wchar_t *path, DiskSpace *out) {
  char utf8[MAX_PATH * 3];
  return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, utf8,
                             sizeof(utf8), NULL, NULL) &&
         diskspace_get(utf8, out);
}

int main(void) {
  wchar_t directory[80];
  wchar_t nested[100];
  wchar_t file[100];
  if (swprintf(directory, _countof(directory),
               L"cdm disk test \u6d4b-%lu-%llu", GetCurrentProcessId(),
               GetTickCount64()) < 0 ||
      swprintf(nested, _countof(nested), L"%ls\\nested \u8bd5", directory) < 0 ||
      swprintf(file, _countof(file), L"%ls\\file \u8bd5", directory) < 0)
    return 1;
  if (!CreateDirectoryW(directory, NULL)) {
    fprintf(stderr, "Could not create the disk-space fixture: %lu\n",
            GetLastError());
    return 1;
  }

  DiskSpace dir_info = {0};
  DiskSpace file_info = {0};
  DiskSpace unused = {1, 2};
  bool directory_ok = get_space(directory, &dir_info);
  bool missing_ok = !get_space(file, &unused);
  char nested_utf8[300];
  char path_utf8[300];
  char resolved[1024];
  bool nested_created = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                               nested, -1, nested_utf8,
                                               sizeof(nested_utf8), NULL, NULL) &&
                        file_ensure_directory(nested_utf8) == 0;
  wchar_t absolute[MAX_PATH];
  DWORD absolute_length = GetFullPathNameW(nested, _countof(absolute), absolute,
                                           NULL);
  char expected[MAX_PATH * 3];
  char configured[MAX_PATH * 3];
  bool state_ok = absolute_length && absolute_length < _countof(absolute) &&
                  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, absolute,
                                      -1, expected, sizeof(expected), NULL, NULL) &&
                  SetEnvironmentVariableW(L"CDM_DATA_HOME", absolute);
  if (state_ok) {
    cdm_path_dir(CDM_PATH_DATA, configured, sizeof(configured));
    state_ok = strcmp(configured, expected) == 0 &&
               cdm_path_ensure(CDM_PATH_DATA) == 0;
  }
  bool path_converted = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                            file, -1, path_utf8,
                                            sizeof(path_utf8), NULL, NULL) != 0;
  bool file_created = path_converted &&
                      file_write_replace(path_utf8, "first", 5);
  bool file_ok = file_created && get_space(file, &file_info) &&
                 file_write_replace(path_utf8, "next", 4) &&
                 file_resolve_existing(path_utf8, resolved, sizeof(resolved)) &&
                 file_path_exists(resolved);
  char *data = file_ok ? file_read_bounded(resolved, 4) : NULL;
  bool io_ok = nested_created && data && strcmp(data, "next") == 0 &&
               file_ensure_directory(resolved) != 0;
  free(data);
  bool invalid_ok = !diskspace_get("\xc0\xaf", &unused) &&
                    !diskspace_get("", &unused) &&
                    !diskspace_get(NULL, &unused) &&
                    !diskspace_get(".", NULL) &&
                    unused.total_bytes == 1 && unused.free_bytes == 2;

  bool file_removed = !file_created || DeleteFileW(file);
  bool nested_removed = !nested_created || RemoveDirectoryW(nested);
  bool directory_removed = RemoveDirectoryW(directory);
  if (!directory_ok || !file_ok || !missing_ok || !invalid_ok ||
      !io_ok || !state_ok || !file_removed || !nested_removed || !directory_removed ||
      !dir_info.total_bytes ||
      file_info.total_bytes != dir_info.total_bytes ||
      dir_info.free_bytes > dir_info.total_bytes ||
      file_info.free_bytes > file_info.total_bytes) {
    fprintf(stderr, "Windows disk-space test failed (directory=%d, file=%d, "
                    "missing=%d, invalid=%d, I/O=%d, cleanup=%d)\n",
            directory_ok, file_ok, missing_ok, invalid_ok, io_ok,
            file_removed && nested_removed && directory_removed);
    return 1;
  }
  return 0;
}
