// SPDX-License-Identifier: MIT
#include "file_io.h"
#include "file_io_windows.h"
#include "ipc_protocol.h"
#include "paths.h"

#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>
#include <winternl.h>

/* The Windows SDK omits the declaration for this ntdll export. FileRenameInfo
 * in SetFileInformationByHandle rejects a directory-relative destination. */
NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(HANDLE file, PIO_STATUS_BLOCK io,
                                             PVOID information, ULONG length,
                                             ULONG information_class);
enum { NT_FILE_RENAME_INFORMATION = 10 };

/* Each component needs at least one character and a separator. */
typedef struct {
  HANDLE directories[IPC_MAX_PATH_LEN / 2];
  size_t count;
  wchar_t *path;
  wchar_t *leaf;
} DownloadPath;

struct WindowsDownloadFile {
  HANDLE handle;
  DownloadPath path;
};

static void close_path(DownloadPath *path) {
  DWORD error = GetLastError();
  while (path->count)
    CloseHandle(path->directories[--path->count]);
  free(path->path);
  SetLastError(error);
}

static bool reserved_name(const wchar_t *name, size_t length) {
  static const wchar_t *const devices[] = {
      L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
  for (size_t i = 0; i < _countof(devices); ++i)
    if (CompareStringOrdinal(name, (int)length, devices[i], -1, TRUE) == CSTR_EQUAL)
      return true;
  return length == 4 && wcschr(L"123456789\u00b9\u00b2\u00b3", name[3]) &&
         (CompareStringOrdinal(name, 3, L"COM", 3, TRUE) == CSTR_EQUAL ||
          CompareStringOrdinal(name, 3, L"LPT", 3, TRUE) == CSTR_EQUAL);
}

static bool valid_component(const wchar_t *name, size_t length) {
  if (!length || length > 255 || name[length - 1] == L'.' || name[length - 1] == L' ')
    return false;
  size_t stem = length;
  for (size_t i = 0; i < length; ++i) {
    if (name[i] < 32 || wcschr(L"<>:\"|?*", name[i]))
      return false;
    if (name[i] == L'.' && stem == length)
      stem = i;
  }
  while (stem && name[stem - 1] == L' ')
    --stem;
  return !reserved_name(name, stem);
}

static wchar_t *local_path(const char *text, bool directory) {
  if (!text || strlen(text) >= IPC_MAX_PATH_LEN)
    return NULL;
  wchar_t *path = file_wide_path(text);
  if (!path)
    return NULL;
  if (wcslen(path) < 3 ||
      !((path[0] >= L'A' && path[0] <= L'Z') ||
        (path[0] >= L'a' && path[0] <= L'z')) ||
      path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) {
    free(path);
    return NULL;
  }
  for (wchar_t *ch = path + 2; *ch; ++ch)
    if (*ch == L'/')
      *ch = L'\\';
  size_t length = wcslen(path);
  if (directory && length > 3 && path[length - 1] == L'\\')
    path[length - 1] = L'\0';
  const wchar_t *part = path + 3;
  while (*part) {
    const wchar_t *end = wcschr(part, L'\\');
    size_t length = end ? (size_t)(end - part) : wcslen(part);
    if (!valid_component(part, length) || (end && !end[1])) {
      free(path);
      return NULL;
    }
    if (!end)
      break;
    part = end + 1;
  }
  return path;
}

static bool local_ntfs(HANDLE directory) {
  wchar_t fs[16], full[IPC_MAX_PATH_LEN + 4];
  DWORD length = GetFinalPathNameByHandleW(directory, full, _countof(full),
                                           VOLUME_NAME_DOS);
  if (length < 7 || length >= _countof(full) ||
      wcsncmp(full, L"\\\\?\\", 4) || full[5] != L':' || full[6] != L'\\')
    return false;
  full[7] = L'\0';
  return GetDriveTypeW(full + 4) == DRIVE_FIXED &&
         GetVolumeInformationByHandleW(directory, NULL, 0, NULL, NULL, NULL,
                                       fs, _countof(fs)) &&
         wcscmp(fs, L"NTFS") == 0;
}

static HANDLE open_child_secure(HANDLE directory, wchar_t *name, size_t length,
                         ACCESS_MASK access, ULONG share, ULONG disposition,
                         ULONG options, PSECURITY_DESCRIPTOR security) {
  UNICODE_STRING relative = {(USHORT)(length * sizeof(*name)),
                             (USHORT)(length * sizeof(*name)), name};
  OBJECT_ATTRIBUTES attributes;
  ULONG object_flags = OBJ_CASE_INSENSITIVE;
  if (!(options & FILE_OPEN_REPARSE_POINT))
    object_flags |= OBJ_DONT_REPARSE;
  InitializeObjectAttributes(&attributes, &relative, object_flags, directory, security);
  IO_STATUS_BLOCK io;
  HANDLE file;
  /* Supply one component. Inspect the reparse object itself if one exists. */
  NTSTATUS status = NtCreateFile(&file, access, &attributes, &io, NULL,
                                 FILE_ATTRIBUTE_NORMAL, share, disposition,
                                 options, NULL, 0);
  if (status < 0) {
    SetLastError(RtlNtStatusToDosError(status));
    return INVALID_HANDLE_VALUE;
  }
  return file;
}

static HANDLE open_child(HANDLE directory, wchar_t *name, size_t length,
                         ACCESS_MASK access, ULONG share, ULONG disposition,
                         ULONG options) {
  return open_child_secure(directory, name, length, access, share, disposition,
                            options | FILE_OPEN_REPARSE_POINT, NULL);
}

static bool regular_object(HANDLE handle, bool directory) {
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(handle, &info))
    return false;
  if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
      !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
      (!directory && info.nNumberOfLinks != 1)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
  }
  return true;
}

static HANDLE parent_handle(const DownloadPath *path) {
  return path->directories[path->count - 1];
}

static bool pin_directory(DownloadPath *path, wchar_t *name, size_t length) {
  HANDLE dir = open_child(parent_handle(path), name, length,
                          FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT);
  if (dir == INVALID_HANDLE_VALUE)
    return false;
  path->directories[path->count++] = dir;
  return regular_object(dir, true);
}

static bool open_path(DownloadPath *path, const char *root, const char *target,
                      bool directory) {
  wchar_t *base = local_path(root, true);
  path->path = local_path(target, directory);
  SetLastError(ERROR_INVALID_NAME);
  if (!base || !path->path)
    goto fail;
  size_t length = wcslen(base);
  bool drive_root = length == 3;
  size_t target_length = wcslen(path->path);
  if (target_length < length || (!directory && target_length == length) ||
      CompareStringOrdinal(base, (int)length, path->path, (int)length, TRUE) != CSTR_EQUAL ||
      (!drive_root && target_length > length && path->path[length] != L'\\'))
    goto fail;

  HANDLE dir = CreateFileW(base, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (dir == INVALID_HANDLE_VALUE)
    goto fail;
  path->directories[path->count++] = dir;
  if (!regular_object(dir, true) || !local_ntfs(dir)) {
    SetLastError(ERROR_ACCESS_DENIED);
    goto fail;
  }

  /* Keep each validated parent open without delete sharing until the output
   * operation finishes. Child opens use directory handles, never a rebuilt
   * absolute path whose ancestors could have changed after validation. */
  wchar_t *part = path->path + length;
  if (*part == L'\\')
    ++part;
  wchar_t *end;
  while ((end = wcschr(part, L'\\')) != NULL) {
    if (!pin_directory(path, part, (size_t)(end - part)))
      goto fail;
    part = end + 1;
  }
  if (directory && *part && !pin_directory(path, part, wcslen(part)))
    goto fail;
  path->leaf = part;
  free(base);
  return true;

fail:
  free(base);
  close_path(path);
  return false;
}

static bool open_download_path(DownloadPath *path, const char *target) {
  char root[IPC_MAX_PATH_LEN];
  if (!cdm_path_windows_download_root(root, sizeof(root))) {
    SetLastError(ERROR_INVALID_NAME);
    return false;
  }
  return open_path(path, root, target, false);
}

static bool read_identity(HANDLE file, FileIdentity *identity) {
  FILE_ID_INFO info;
  if (!GetFileInformationByHandleEx(file, FileIdInfo, &info, sizeof(info)))
    return false;
  identity->volume = info.VolumeSerialNumber;
  memcpy(identity->id, info.FileId.Identifier, sizeof(identity->id));
  return true;
}

static bool same_identity(HANDLE file, const FileIdentity *identity) {
  if (!identity)
    return true;
  FileIdentity actual;
  if (!read_identity(file, &actual))
    return false;
  if (actual.volume == identity->volume &&
      !memcmp(actual.id, identity->id, sizeof(actual.id)))
    return true;
  SetLastError(ERROR_FILE_INVALID);
  return false;
}

static void close_file(HANDLE file) {
  DWORD error = GetLastError();
  CloseHandle(file);
  SetLastError(error);
}

static HANDLE open_output(const DownloadPath *path, ACCESS_MASK access,
                          ULONG share, ULONG disposition, ULONG options,
                          const FileIdentity *identity) {
  HANDLE file = open_child(parent_handle(path), path->leaf, wcslen(path->leaf),
                            access | FILE_READ_ATTRIBUTES | SYNCHRONIZE, share,
                            disposition, options | FILE_NON_DIRECTORY_FILE);
  if (file != INVALID_HANDLE_VALUE &&
      (!regular_object(file, false) || !same_identity(file, identity))) {
    close_file(file);
    return INVALID_HANDLE_VALUE;
  }
  return file;
}

bool file_download_destination_allowed(const char *root, const char *target) {
  DownloadPath path = {0};
  if (!open_path(&path, root, target, false))
    return false;
  HANDLE file = open_output(&path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL);
  bool allowed = file != INVALID_HANDLE_VALUE || GetLastError() == ERROR_FILE_NOT_FOUND;
  if (file != INVALID_HANDLE_VALUE)
    close_file(file);
  close_path(&path);
  return allowed;
}

bool file_download_directory_allowed(const char *root, const char *target) {
  DownloadPath path = {0};
  if (!open_path(&path, root, target, true))
    return false;
  close_path(&path);
  return true;
}

static bool delete_open_file(HANDLE file) {
  FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
  return SetFileInformationByHandle(file, FileDispositionInfo, &disposition,
                                    sizeof(disposition)) != 0;
}

static bool set_length(HANDLE file, uint64_t size) {
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  if (size && getenv("CDM_TEST_DISK_FULL_ALLOCATE")) {
    SetLastError(ERROR_DISK_FULL);
    return false;
  }
#endif
  DWORD ignored;
  if (size && !DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0,
                              &ignored, NULL))
    return false;
  FILE_END_OF_FILE_INFO end = {.EndOfFile.QuadPart = (LONGLONG)size};
  return SetFileInformationByHandle(file, FileEndOfFileInfo, &end, sizeof(end)) != 0;
}

int file_download_reserve(const char *target, uint64_t size, FileIdentity *identity) {
  if (size > INT64_MAX) {
    SetLastError(ERROR_ARITHMETIC_OVERFLOW);
    return -1;
  }
  DownloadPath path = {0};
  if (!open_download_path(&path, target))
    return -1;
  HANDLE file = open_child(parent_handle(&path), path.leaf, wcslen(path.leaf),
                            GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                            0, FILE_CREATE,
                            FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  int result = -1;
  if (file != INVALID_HANDLE_VALUE) {
    if (regular_object(file, false) &&
        (!identity || read_identity(file, identity)) && (!size || set_length(file, size))) {
      result = 0;
    } else {
      DWORD error = GetLastError();
      if (delete_open_file(file))
        SetLastError(error);
    }
    close_file(file);
  } else if (GetLastError() == ERROR_FILE_EXISTS ||
             GetLastError() == ERROR_ALREADY_EXISTS) {
    result = -2;
  }
  close_path(&path);
  return result;
}

int file_preallocate(const char *path, uint64_t size) {
  return file_download_reserve(path, size, NULL);
}

static int resize_reservation(const char *target, uint64_t size,
                              const FileIdentity *identity, bool reset) {
  if (size > INT64_MAX) {
    SetLastError(ERROR_ARITHMETIC_OVERFLOW);
    return -1;
  }
  DownloadPath path = {0};
  if (!open_download_path(&path, target))
    return -1;
  HANDLE file = open_output(&path, GENERIC_WRITE, 0, FILE_OPEN,
                            FILE_SYNCHRONOUS_IO_NONALERT, identity);
  int result = -1;
  if (file != INVALID_HANDLE_VALUE) {
    LARGE_INTEGER existing;
    if (GetFileSizeEx(file, &existing)) {
      if (existing.QuadPart != 0 && !reset)
        SetLastError(ERROR_FILE_EXISTS);
      else if ((!existing.QuadPart || set_length(file, 0)) &&
               (!size || set_length(file, size)))
        result = 0;
    }
    close_file(file);
  }
  close_path(&path);
  return result;
}

int file_preallocate_reserved(const char *path, uint64_t size) {
  return resize_reservation(path, size, NULL, false);
}

int file_download_resize_owned(const char *path, uint64_t size,
                               const FileIdentity *identity) {
  if (!identity) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return -1;
  }
  return resize_reservation(path, size, identity, false);
}

int file_download_reset_owned(const char *path, uint64_t size,
                              const FileIdentity *identity) {
  if (!identity) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return -1;
  }
  return resize_reservation(path, size, identity, true);
}

int file_download_remove_owned(const char *target, const FileIdentity *identity) {
  if (!identity) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return -1;
  }
  DownloadPath path = {0};
  if (!open_download_path(&path, target))
    return -1;
  HANDLE file = open_output(&path, DELETE, 0, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT,
                            identity);
  int result = -1;
  if (file != INVALID_HANDLE_VALUE) {
    if (delete_open_file(file))
      result = 0;
    close_file(file);
  }
  close_path(&path);
  return result;
}

static FileHandle open_writer(const char *path, const FileIdentity *identity) {
  FileHandle file = calloc(1, sizeof(*file));
  if (!file) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return INVALID_FILE_HANDLE;
  }
  if (open_download_path(&file->path, path)) {
    file->handle = open_output(&file->path, GENERIC_WRITE, FILE_SHARE_READ,
                               FILE_OPEN, 0, identity);
    if (file->handle != INVALID_HANDLE_VALUE)
      return file;
    close_path(&file->path);
  }
  free(file);
  return INVALID_FILE_HANDLE;
}

FileHandle file_open_rw(const char *path) {
  return open_writer(path, NULL);
}

FileHandle file_download_open_owned(const char *path, const FileIdentity *identity) {
  if (!identity) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return INVALID_FILE_HANDLE;
  }
  return open_writer(path, identity);
}

FileHandle file_download_guard_output(const char *path, const FileIdentity *expected,
                                      FileIdentity *actual) {
  FileHandle file = calloc(1, sizeof(*file));
  if (!file) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return INVALID_FILE_HANDLE;
  }
  if (open_download_path(&file->path, path)) {
    file->handle = open_output(&file->path, GENERIC_READ, FILE_SHARE_READ, FILE_OPEN,
                               FILE_SYNCHRONOUS_IO_NONALERT, expected);
    if (file->handle != INVALID_HANDLE_VALUE) {
      if (read_identity(file->handle, actual))
        return file;
      close_file(file->handle);
    }
    close_path(&file->path);
  }
  free(file);
  return INVALID_FILE_HANDLE;
}

static bool owned_private_directory(HANDLE directory) {
  PSECURITY_DESCRIPTOR descriptor = NULL;
  PSID owner;
  PACL acl;
  if (GetSecurityInfo(directory, SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, NULL, &acl, NULL, &descriptor) != ERROR_SUCCESS)
    return false;
  HANDLE token = NULL;
  union {
    TOKEN_USER user;
    unsigned char bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
  } identity;
  DWORD size = sizeof(identity), revision;
  SECURITY_DESCRIPTOR_CONTROL control;
  bool ok = acl && owner &&
            OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) &&
            GetTokenInformation(token, TokenUser, &identity, size, &size) &&
            EqualSid(owner, identity.user.User.Sid) &&
            GetSecurityDescriptorControl(descriptor, &control, &revision) &&
            (control & SE_DACL_PROTECTED);
  for (DWORD i = 0; ok && i < acl->AceCount; ++i) {
    ACCESS_ALLOWED_ACE *ace;
    ok = GetAce(acl, i, (void **)&ace) &&
         ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
         (EqualSid(&ace->SidStart, owner) ||
          IsWellKnownSid(&ace->SidStart, WinCreatorOwnerRightsSid) ||
          IsWellKnownSid(&ace->SidStart, WinLocalSystemSid));
  }
  if (token)
    CloseHandle(token);
  LocalFree(descriptor);
  return ok;
}

static HANDLE open_quarantine_directory(HANDLE parent) {
  wchar_t name[] = L".quarantine";
  ACCESS_MASK access =
      FILE_ADD_FILE | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE;
  ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE;
  HANDLE directory = open_child(parent, name, _countof(name) - 1, access, share,
                                FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT);
  if (directory == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) {
    PSECURITY_DESCRIPTOR security;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)", SDDL_REVISION_1, &security, NULL))
      return INVALID_HANDLE_VALUE;
    directory = open_child_secure(parent, name, _countof(name) - 1, access, share,
        FILE_CREATE, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, security);
    DWORD error = GetLastError();
    LocalFree(security);
    if (directory == INVALID_HANDLE_VALUE) {
      if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
        directory = open_child(parent, name, _countof(name) - 1, access, share,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT);
      else
        SetLastError(error);
    }
  }
  if (directory == INVALID_HANDLE_VALUE)
    return directory;
  if (!regular_object(directory, true) || !owned_private_directory(directory)) {
    CloseHandle(directory);
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_HANDLE_VALUE;
  }
  return directory;
}

static bool rename_child(HANDLE file, HANDLE directory, const wchar_t *name,
                         size_t length) {
  union {
    FILE_RENAME_INFO info;
    unsigned char bytes[sizeof(FILE_RENAME_INFO) + 256 * sizeof(wchar_t)];
  } rename = {0};
  rename.info.RootDirectory = directory;
  rename.info.FileNameLength = (DWORD)(length * sizeof(*name));
  memcpy(rename.bytes + offsetof(FILE_RENAME_INFO, FileName), name,
         rename.info.FileNameLength);
  IO_STATUS_BLOCK io;
  NTSTATUS status = NtSetInformationFile(file, &io, &rename,
      (ULONG)(offsetof(FILE_RENAME_INFO, FileName) + rename.info.FileNameLength),
      NT_FILE_RENAME_INFORMATION);
  if (status < 0) {
    SetLastError(RtlNtStatusToDosError(status));
    return false;
  }
  return true;
}

static bool move_to_quarantine(HANDLE file, HANDLE directory, const DownloadPath *path,
                               char *out, size_t out_size) {
  /* NTFS limits each component to 255 UTF-16 code units. */
  wchar_t name[256];
  for (unsigned int suffix = 0; suffix < 1000000; ++suffix) {
    int length = suffix ? swprintf(name, 256, L"%ls.%u", path->leaf, suffix)
                        : swprintf(name, 256, L"%ls", path->leaf);
    if (length < 0) {
      SetLastError(ERROR_FILENAME_EXCED_RANGE);
      return false;
    }
    wchar_t full[IPC_MAX_PATH_LEN];
    if (swprintf(full, _countof(full), L"%.*ls.quarantine\\%ls",
                 (int)(path->leaf - path->path), path->path, name) < 0 ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, out,
                             out_size > INT_MAX ? INT_MAX : (int)out_size,
                             NULL, NULL))
      return false;
    if (rename_child(file, directory, name, (size_t)length))
      return true;
    DWORD error = GetLastError();
    if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS)
      return false;
  }
  return false;
}

static int quarantine_file(HANDLE file, HANDLE directory, const DownloadPath *path,
                            char *out, size_t out_size,
                            bool (*commit)(const char *, void *), void *context) {
  PSECURITY_DESCRIPTOR previous = NULL, private = NULL;
  PACL prior_acl, private_acl;
  BOOL present, defaulted;
  SECURITY_DESCRIPTOR_CONTROL control;
  DWORD revision;
  DWORD error = GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                NULL, NULL, &prior_acl, NULL, &previous);
  if (error != ERROR_SUCCESS) {
    SetLastError(error);
    return -1;
  }
  bool protected = GetSecurityDescriptorControl(previous, &control, &revision) &&
                   (control & SE_DACL_PROTECTED);
  bool changed = ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"D:P(A;;FA;;;OW)(A;;FA;;;SY)", SDDL_REVISION_1, &private, NULL) &&
      GetSecurityDescriptorDacl(private, &present, &private_acl, &defaulted);
  if (changed) {
    error = SetSecurityInfo(file, SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        NULL, NULL, private_acl, NULL);
    changed = error == ERROR_SUCCESS;
    if (!changed)
      SetLastError(error);
  }
  bool moved = changed && move_to_quarantine(file, directory, path, out, out_size);
  error = GetLastError();
  int result = moved ? 0 : -1;
  if (moved && commit && !commit(out, context)) {
    if (rename_child(file, parent_handle(path), path->leaf, wcslen(path->leaf))) {
      moved = false;
      result = -1;
      error = ERROR_WRITE_FAULT;
    } else {
      /* The original name may have been claimed. Never replace that file. */
      result = -2;
      error = GetLastError();
    }
  }
  if (changed && !moved) {
    SECURITY_INFORMATION restore = DACL_SECURITY_INFORMATION |
        (protected ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
    SetSecurityInfo(file, SE_FILE_OBJECT, restore, NULL, NULL, prior_acl, NULL);
  }
  LocalFree(private);
  LocalFree(previous);
  SetLastError(error);
  return result;
}

int file_download_quarantine_commit(const char *target, const FileIdentity *identity,
                                    char *out, size_t out_size,
                                    bool (*commit)(const char *, void *), void *context) {
  if (!out || !out_size) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return -1;
  }
  DownloadPath path = {0};
  if (!open_download_path(&path, target))
    return -1;
  HANDLE file = open_output(&path, DELETE | READ_CONTROL | WRITE_DAC, 0, FILE_OPEN,
                            FILE_SYNCHRONOUS_IO_NONALERT, identity);
  int result = -1;
  if (file != INVALID_HANDLE_VALUE) {
    HANDLE directory = open_quarantine_directory(parent_handle(&path));
    if (directory != INVALID_HANDLE_VALUE) {
      result = quarantine_file(file, directory, &path, out, out_size, commit, context);
      close_file(directory);
    }
    close_file(file);
  }
  close_path(&path);
  return result;
}

int file_download_quarantine(const char *target, const FileIdentity *identity,
                             char *out, size_t out_size) {
  return file_download_quarantine_commit(target, identity, out, out_size, NULL, NULL);
}

FILE *file_download_read_owned(const char *target, const FileIdentity *identity,
                              uint64_t *size) {
  if (!identity || !size)
    return NULL;
  DownloadPath path = {0};
  if (!open_download_path(&path, target))
    return NULL;
  HANDLE handle = open_output(&path, GENERIC_READ, FILE_SHARE_READ, FILE_OPEN,
                              FILE_SYNCHRONOUS_IO_NONALERT, identity);
  close_path(&path);
  if (handle == INVALID_HANDLE_VALUE)
    return NULL;
  LARGE_INTEGER length;
  if (!GetFileSizeEx(handle, &length)) {
    close_file(handle);
    return NULL;
  }
  int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
  if (fd < 0) {
    close_file(handle);
    return NULL;
  }
  FILE *file = _fdopen(fd, "rb");
  if (!file)
    _close(fd);
  else
    *size = (uint64_t)length.QuadPart;
  return file;
}

int file_pwrite(FileHandle file, const void *buffer, size_t size, uint64_t offset) {
  if (offset > INT64_MAX || size > MAXDWORD || size > (uint64_t)INT64_MAX - offset) {
    SetLastError(ERROR_ARITHMETIC_OVERFLOW);
    return -1;
  }
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  if (offset >= 64 * 1024 && getenv("CDM_TEST_DISK_FULL_WRITE")) {
    SetLastError(ERROR_DISK_FULL);
    return -1;
  }
#endif
  OVERLAPPED operation = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)(offset >> 32)};
  operation.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!operation.hEvent)
    return -1;
  DWORD written = 0;
  BOOL ok = WriteFile(file->handle, buffer, (DWORD)size, &written, &operation);
  if (!ok && GetLastError() == ERROR_IO_PENDING)
    ok = GetOverlappedResult(file->handle, &operation, &written, TRUE);
  if (ok && written != size)
    SetLastError(ERROR_WRITE_FAULT);
  close_file(operation.hEvent);
  return ok && written == size ? 0 : -1;
}

bool file_download_flush(FileHandle file) {
  return FlushFileBuffers(file->handle) != 0;
}

bool file_download_handle_size(FileHandle file, uint64_t *size) {
  LARGE_INTEGER length;
  if (!GetFileSizeEx(file->handle, &length))
    return false;
  *size = (uint64_t)length.QuadPart;
  return true;
}

bool file_download_disk_full(void) {
  DWORD error = GetLastError();
  return error == ERROR_DISK_FULL || error == ERROR_HANDLE_DISK_FULL;
}

bool file_download_size_owned(const char *target, const FileIdentity *identity,
                              uint64_t *size) {
  if (!size) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  DownloadPath path = {0};
  if (!open_download_path(&path, target))
    return false;
  HANDLE file = open_output(&path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, identity);
  bool ok = false;
  if (file != INVALID_HANDLE_VALUE) {
    LARGE_INTEGER length;
    ok = GetFileSizeEx(file, &length) != 0;
    if (ok)
      *size = (uint64_t)length.QuadPart;
    close_file(file);
  }
  close_path(&path);
  return ok;
}

bool file_download_size(const char *target, uint64_t *size) {
  return file_download_size_owned(target, NULL, size);
}

uint64_t file_get_size(const char *path) {
  uint64_t size = 0;
  file_download_size(path, &size);
  return size;
}

void file_close(FileHandle file) {
  if (file) {
    close_file(file->handle);
    close_path(&file->path);
    free(file);
  }
}
