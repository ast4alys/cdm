#include "diskspace.h"

#ifndef _WIN32
#include <sys/statvfs.h>

bool diskspace_get(const char *path, DiskSpace *out) {
  if (!path || !*path || !out)
    return false;
  struct statvfs fs;
  if (statvfs(path, &fs) != 0 || !fs.f_frsize || !fs.f_blocks)
    return false;
  if (fs.f_blocks > UINT64_MAX / fs.f_frsize ||
      fs.f_bavail > UINT64_MAX / fs.f_frsize)
    return false;
  out->total_bytes = (uint64_t)fs.f_blocks * fs.f_frsize;
  out->free_bytes = (uint64_t)fs.f_bavail * fs.f_frsize;
  if (out->free_bytes > out->total_bytes)
    out->free_bytes = out->total_bytes;
  return true;
}
#else
#define WIN32_LEAN_AND_MEAN
#include <stdlib.h>
#include <windows.h>

static bool diskspace_get_directory(const wchar_t *path, DiskSpace *out) {
  ULARGE_INTEGER available;
  ULARGE_INTEGER total;
  if (!GetDiskFreeSpaceExW(path, &available, &total, NULL) || !total.QuadPart)
    return false;
  out->total_bytes = total.QuadPart;
  out->free_bytes = available.QuadPart;
  if (out->free_bytes > out->total_bytes)
    out->free_bytes = out->total_bytes;
  return true;
}

static bool diskspace_get_file_volume(const wchar_t *path, DiskSpace *out) {
  DWORD capacity = GetFullPathNameW(path, 0, NULL, NULL);
  if (!capacity || capacity > 32767)
    return false;
  wchar_t *full_path = malloc((size_t)capacity * sizeof(*full_path));
  wchar_t *volume_path = malloc(((size_t)capacity + 1) * sizeof(*volume_path));
  bool ok = false;
  if (full_path && volume_path) {
    DWORD length = GetFullPathNameW(path, capacity, full_path, NULL);
    ok = length && length < capacity &&
         GetVolumePathNameW(full_path, volume_path, capacity + 1) &&
         diskspace_get_directory(volume_path, out);
  }
  free(volume_path);
  free(full_path);
  return ok;
}

bool diskspace_get(const char *path, DiskSpace *out) {
  if (!path || !*path || !out)
    return false;
  int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                                   NULL, 0);
  if (!length)
    return false;
  wchar_t *wide = malloc((size_t)length * sizeof(*wide));
  if (!wide)
    return false;
  bool ok = false;
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                          length)) {
    ok = diskspace_get_directory(wide, out);
    if (!ok) {
      DWORD attrs = GetFileAttributesW(wide);
      if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        ok = diskspace_get_file_volume(wide, out);
    }
  }
  free(wide);
  return ok;
}
#endif
