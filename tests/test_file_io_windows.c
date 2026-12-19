// SPDX-License-Identifier: MIT
#include "file_io.h"
#include "media_storage.h"
#include "paths.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <winioctl.h>

#define CHECK(expr)                                                            \
  do {                                                                        \
    if (!(expr)) {                                                            \
      fprintf(stderr, "line %d: %s (Win32 error %lu)\n", __LINE__, #expr,         \
              GetLastError());                                                 \
      result = 1;                                                             \
      goto cleanup;                                                           \
    }                                                                         \
  } while (0)

typedef struct {
  FileHandle handle;
  uint64_t offset;
  char marker;
} Write;

static DWORD WINAPI write_marker(void *arg) {
  Write *write = arg;
  HANDLE event = file_write_event_create();
  if (!event)
    return 1;
  bool ok = file_pwrite_with_event(write->handle, &write->marker, 1,
                                   write->offset, event) == 0 &&
            file_pwrite_with_event(write->handle, &write->marker, 1,
                                   write->offset + 1, event) == 0;
  file_write_event_close(event);
  return ok ? 0 : 1;
}

static bool read_marker(FILE *file, uint64_t offset, char marker) {
  return _fseeki64(file, (int64_t)offset, SEEK_SET) == 0 && fgetc(file) == marker;
}

static bool to_utf8(const wchar_t *path, char out[1024]) {
  return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, out,
                            1024, NULL, NULL) != 0;
}

static bool make_junction(const wchar_t *junction, const wchar_t *target) {
  struct {
    DWORD tag;
    USHORT data_length, reserved;
    USHORT substitute_offset, substitute_length, print_offset, print_length;
    wchar_t names[MAX_PATH + 5];
  } data = {.tag = IO_REPARSE_TAG_MOUNT_POINT};
  int length = swprintf(data.names, _countof(data.names), L"\\??\\%ls", target);
  if (length < 0 || (size_t)length + 2 > _countof(data.names) ||
      !CreateDirectoryW(junction, NULL))
    return false;
  data.substitute_length = (USHORT)(length * sizeof(wchar_t));
  data.print_offset = (USHORT)(data.substitute_length + sizeof(wchar_t));
  data.data_length = (USHORT)(8 + data.print_offset + sizeof(wchar_t));
  HANDLE directory = CreateFileW(junction, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                                 FILE_FLAG_OPEN_REPARSE_POINT |
                                     FILE_FLAG_BACKUP_SEMANTICS,
                                 NULL);
  if (directory == INVALID_HANDLE_VALUE)
    return false;
  DWORD returned;
  BOOL ok = DeviceIoControl(directory, FSCTL_SET_REPARSE_POINT, &data,
                            data.data_length + 8, NULL, 0, &returned, NULL);
  CloseHandle(directory);
  return ok != 0;
}

static bool reject_quarantine_update(const char *path, void *context) {
  bool *called = context;
  *called = strstr(path, "\\.quarantine\\reserved.bin") != NULL;
  return false;
}

static int test_destination_policy(const wchar_t *root) {
  int result = 0;
  wchar_t sibling[MAX_PATH] = {0}, sentinel[MAX_PATH] = {0};
  wchar_t junction[MAX_PATH] = {0}, alias[MAX_PATH] = {0};
  wchar_t quarantine[MAX_PATH] = {0};
  wchar_t reserved[MAX_PATH] = {0}, moved[MAX_PATH] = {0}, candidate[MAX_PATH];
  char path[1024], sentinel_path[1024] = {0}, reserve_path[1024], junction_path[1024];
  FILE *reader = NULL;
  FileHandle handle = INVALID_FILE_HANDLE;
  FileIdentity identity;
  uint64_t size = 37;

  CHECK(swprintf(sibling, _countof(sibling), L"%ls-other", root) > 0);
  CHECK(CreateDirectoryW(sibling, NULL));
  CHECK(swprintf(sentinel, _countof(sentinel), L"%ls\\keep.bin", sibling) > 0);
  CHECK(to_utf8(sentinel, sentinel_path));
  CHECK(file_write_replace(sentinel_path, "sentinel", 8));
  CHECK(!cdm_path_download_destination_allowed(sentinel_path));
  CHECK(file_open_rw(sentinel_path) == INVALID_FILE_HANDLE);
  CHECK(!cdm_path_download_destination_allowed("C:relative.bin"));
  CHECK(!cdm_path_download_destination_allowed("\\\\server\\share\\file.bin"));
  CHECK(!cdm_path_download_destination_allowed("\\\\?\\C:\\file.bin"));
  CHECK(to_utf8(root, path));
  CHECK(cdm_path_windows_download_dir_allowed(path));

  static const wchar_t *const invalid_names[] = {
      L"keep.bin:stream", L"NUL.txt", L"COM\u00b9.log", L"trailing.", L"..\\keep.bin"};
  for (size_t i = 0; i < _countof(invalid_names); ++i) {
    CHECK(swprintf(candidate, _countof(candidate), L"%ls\\%ls", root,
                   invalid_names[i]) > 0);
    CHECK(to_utf8(candidate, path));
    CHECK(!cdm_path_download_destination_allowed(path));
    CHECK(file_preallocate(path, 0) == -1);
  }

  CHECK(swprintf(candidate, _countof(candidate), L"%ls/leaf.bin", root) > 0);
  candidate[0] = candidate[0] >= L'a' && candidate[0] <= L'z'
                     ? (wchar_t)(candidate[0] - L'a' + L'A')
                     : (wchar_t)(candidate[0] - L'A' + L'a');
  CHECK(to_utf8(candidate, path));
  CHECK(cdm_path_download_destination_allowed(path));
  CHECK(!file_download_size(path, &size) && GetLastError() == ERROR_FILE_NOT_FOUND);
  CHECK(size == 37);

  CHECK(swprintf(junction, _countof(junction), L"%ls\\folder", root) > 0);
  CHECK(CreateDirectoryW(junction, NULL));
  CHECK(swprintf(candidate, _countof(candidate), L"%ls\\keep.bin", junction) > 0);
  CHECK(to_utf8(candidate, junction_path));
  CHECK(cdm_path_download_destination_allowed(junction_path));
  FileIdentity child_identity;
  CHECK(file_download_reserve(junction_path, 0, &child_identity) == 0);
  handle = file_download_open_owned(junction_path, &child_identity);
  CHECK(handle != INVALID_FILE_HANDLE);
  CHECK(swprintf(candidate, _countof(candidate), L"%ls\\renamed", root) > 0);
  CHECK(!MoveFileW(junction, candidate));
  file_close(handle);
  handle = INVALID_FILE_HANDLE;
  CHECK(file_download_remove_owned(junction_path, &child_identity) == 0);
  CHECK(RemoveDirectoryW(junction));
  CHECK(make_junction(junction, sibling));
  CHECK(to_utf8(junction, path));
  CHECK(!cdm_path_windows_download_dir_allowed(path));
  CHECK(!cdm_path_download_destination_allowed(path));
  CHECK(!cdm_path_download_destination_allowed(junction_path));
  CHECK(file_preallocate(junction_path, 0) == -1);
  CHECK(file_open_rw(junction_path) == INVALID_FILE_HANDLE);
  CHECK(file_download_remove_owned(junction_path, &(FileIdentity){0}) == -1);
  CHECK(!media_stage_open(1, junction_path, &child_identity));

  CHECK(swprintf(alias, _countof(alias), L"%ls\\alias.bin", root) > 0);
  CHECK(CreateHardLinkW(alias, sentinel, NULL));
  CHECK(to_utf8(alias, path));
  CHECK(!cdm_path_download_destination_allowed(path));
  CHECK(file_open_rw(path) == INVALID_FILE_HANDLE);

  CHECK(swprintf(reserved, _countof(reserved), L"%ls\\reserved.bin", root) > 0);
  CHECK(to_utf8(reserved, reserve_path));
  CHECK(file_download_reserve(reserve_path, 0, &identity) == 0);
  CHECK(file_download_size(reserve_path, &size) && size == 0);
  handle = file_download_open_owned(reserve_path, &identity);
  CHECK(handle != INVALID_FILE_HANDLE);
  CHECK(!file_download_size(reserve_path, NULL));
  file_close(handle);
  handle = INVALID_FILE_HANDLE;
  CHECK(swprintf(moved, _countof(moved), L"%ls\\original.bin", root) > 0);
  CHECK(MoveFileW(reserved, moved));
  CHECK(file_preallocate(reserve_path, 0) == 0);
  CHECK(file_download_resize_owned(reserve_path, 1024, &identity) == -1);
  CHECK(file_download_open_owned(reserve_path, &identity) == INVALID_FILE_HANDLE);
  CHECK(file_download_remove_owned(reserve_path, &identity) == -1);
  CHECK(file_download_size(reserve_path, &size) && size == 0);
  CHECK(DeleteFileW(reserved) && MoveFileW(moved, reserved));
  CHECK(file_download_resize_owned(reserve_path, 16, &identity) == 0);
  CHECK(file_download_size(reserve_path, &size) && size == 16);

  CHECK(swprintf(quarantine, _countof(quarantine), L"%ls\\.quarantine", root) > 0);
  CHECK(make_junction(quarantine, sibling));
  char quarantined[1024];
  CHECK(file_download_quarantine(reserve_path, &identity, quarantined,
                                 sizeof(quarantined)) == -1);
  CHECK(file_download_size_owned(reserve_path, &identity, &size) && size == 16);
  CHECK(RemoveDirectoryW(quarantine));
  bool called = false;
  CHECK(file_download_quarantine_commit(reserve_path, &identity, quarantined,
        sizeof(quarantined), reject_quarantine_update, &called) == -1);
  CHECK(called && !file_path_exists(quarantined));
  CHECK(file_download_size_owned(reserve_path, &identity, &size) && size == 16);
  CHECK(RemoveDirectoryW(quarantine));
  quarantine[0] = 0;
  CHECK(file_download_remove_owned(reserve_path, &identity) == 0);

  reader = file_fopen(sentinel_path, "rb");
  char actual[8];
  CHECK(reader && fread(actual, 1, sizeof(actual), reader) == sizeof(actual) &&
        !memcmp(actual, "sentinel", sizeof(actual)));

cleanup:
  if (reader)
    fclose(reader);
  file_close(handle);
  if (reserved[0])
    DeleteFileW(reserved);
  if (moved[0])
    DeleteFileW(moved);
  if (alias[0])
    DeleteFileW(alias);
  if (junction[0])
    RemoveDirectoryW(junction);
  if (quarantine[0])
    RemoveDirectoryW(quarantine);
  if (sentinel[0])
    DeleteFileW(sentinel);
  if (sibling[0])
    RemoveDirectoryW(sibling);
  return result;
}

int main(void) {
  int result = 0;
  wchar_t root[MAX_PATH] = {0}, file[MAX_PATH] = {0}, invalid[MAX_PATH] = {0};
  char path[1024], invalid_path[1024];
  HANDLE threads[2] = {NULL, NULL};
  FileHandle output = INVALID_FILE_HANDLE;
  FILE *reader = NULL;
  bool created_root = false;
  uint64_t boundary = UINT64_C(1) << 32;

  DWORD current_length = GetCurrentDirectoryW(_countof(root), root);
  CHECK(current_length && current_length < _countof(root));
  size_t length = wcslen(root);
  CHECK(swprintf(root + length, _countof(root) - length,
                 L"\\cdm io \u6d4b-%lu-%llu", GetCurrentProcessId(),
                 GetTickCount64()) > 0);
  CHECK(CreateDirectoryW(root, NULL));
  created_root = true;
  CHECK(SetEnvironmentVariableW(L"DOWNLOADMGR_ROOT", root));
  CHECK(swprintf(file, _countof(file), L"%ls\\output \u8bd5.bin", root) > 0);
  CHECK(swprintf(invalid, _countof(invalid), L"%ls\\invalid.bin", root) > 0);
  CHECK(WideCharToMultiByte(CP_UTF8, 0, file, -1, path, sizeof(path), NULL, NULL));
  CHECK(WideCharToMultiByte(CP_UTF8, 0, invalid, -1, invalid_path,
                            sizeof(invalid_path), NULL, NULL));

  CHECK(file_preallocate(path, boundary + 16) == 0);
  DWORD attributes = GetFileAttributesW(file);
  CHECK(attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_SPARSE_FILE));
  CHECK(file_get_size(path) == boundary + 16);
  CHECK(file_preallocate(invalid_path, (uint64_t)INT64_MAX + 1) == -1);
  CHECK(!file_path_exists(invalid_path));
  CHECK(file_preallocate(invalid_path, INT64_MAX) == -1);
  CHECK(!file_path_exists(invalid_path));
  CHECK(file_preallocate(invalid_path, 0) == 0);
  output = file_open_rw(invalid_path);
  CHECK(output != INVALID_FILE_HANDLE);
  CHECK(file_handle_preallocate(output, 1024 * 1024));
  CHECK(file_handle_allocated_size(output) >= 1024 * 1024);
  CHECK(file_get_size(invalid_path) == 1024 * 1024);
  file_close(output);
  output = file_open_rw(path);
  CHECK(output != INVALID_FILE_HANDLE);
  Write writes[] = {{output, boundary - 1, 'A'}, {output, boundary + 7, 'B'}};
  for (int i = 0; i < 2; ++i) {
    threads[i] = CreateThread(NULL, 0, write_marker, &writes[i], 0, NULL);
    CHECK(threads[i]);
  }
  CHECK(WaitForMultipleObjects(2, threads, TRUE, INFINITE) == WAIT_OBJECT_0);
  for (int i = 0; i < 2; ++i) {
    DWORD exit_code;
    CHECK(GetExitCodeThread(threads[i], &exit_code) && exit_code == 0);
  }
  CHECK(file_handle_flush(output));
  CHECK(file_pwrite(output, "X", 1, (uint64_t)INT64_MAX) == -1);
  CHECK(file_pwrite(output, "X", (size_t)MAXDWORD + 1, 0) == -1);
  file_close(output);
  output = INVALID_FILE_HANDLE;
  CHECK(file_preallocate(path, 0) == -2);
  reader = file_fopen(path, "rb");
  CHECK(reader && read_marker(reader, boundary - 1, 'A') &&
        read_marker(reader, boundary, 'A') && read_marker(reader, boundary + 7, 'B') &&
        read_marker(reader, boundary + 8, 'B') && read_marker(reader, 7, 0));
  fclose(reader);
  reader = NULL;
  output = file_open_rw(path);
  CHECK(output != INVALID_FILE_HANDLE && file_handle_resize(output, 0));
  CHECK(file_handle_preallocate(output, 1024 * 1024));
  CHECK(file_handle_allocated_size(output) >= 1024 * 1024);
  attributes = GetFileAttributesW(file);
  CHECK(attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_SPARSE_FILE));
  file_close(output);
  output = INVALID_FILE_HANDLE;
  CHECK(test_destination_policy(root) == 0);

cleanup:
  for (int i = 0; i < 2; ++i) {
    if (threads[i]) {
      WaitForSingleObject(threads[i], INFINITE);
      CloseHandle(threads[i]);
    }
  }
  if (reader)
    fclose(reader);
  file_close(output);
  if (file[0])
    DeleteFileW(file);
  if (invalid[0])
    DeleteFileW(invalid);
  if (created_root)
    RemoveDirectoryW(root);
  return result;
}
