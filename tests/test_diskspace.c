// SPDX-License-Identifier: MIT
#include "diskspace.h"

#define WIN32_LEAN_AND_MEAN
#include <stdio.h>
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
  wchar_t file[100];
  if (swprintf(directory, _countof(directory),
               L"cdm disk test \u6d4b-%lu-%llu", GetCurrentProcessId(),
               GetTickCount64()) < 0 ||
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
  HANDLE fixture = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, NULL);
  bool file_created = fixture != INVALID_HANDLE_VALUE;
  if (file_created)
    CloseHandle(fixture);
  bool file_ok = file_created && get_space(file, &file_info);
  bool invalid_ok = !diskspace_get("\xc0\xaf", &unused) &&
                    !diskspace_get("", &unused) &&
                    !diskspace_get(NULL, &unused) &&
                    !diskspace_get(".", NULL) &&
                    unused.total_bytes == 1 && unused.free_bytes == 2;

  bool file_removed = !file_created || DeleteFileW(file);
  bool directory_removed = RemoveDirectoryW(directory);
  if (!directory_ok || !file_ok || !missing_ok || !invalid_ok ||
      !file_removed || !directory_removed || !dir_info.total_bytes ||
      file_info.total_bytes != dir_info.total_bytes ||
      dir_info.free_bytes > dir_info.total_bytes ||
      file_info.free_bytes > file_info.total_bytes) {
    fprintf(stderr, "Windows disk-space test failed (directory=%d, file=%d, "
                    "missing=%d, invalid=%d, cleanup=%d)\n",
            directory_ok, file_ok, missing_ok, invalid_ok,
            file_removed && directory_removed);
    return 1;
  }
  return 0;
}
