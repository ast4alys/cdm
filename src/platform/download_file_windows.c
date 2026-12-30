// SPDX-License-Identifier: MIT
#include "file_io.h"
#include "file_io_windows.h"
#include "ipc_protocol.h"
#include "media_storage.h"
#include "paths.h"

#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <winioctl.h>
#include <winternl.h>

/* The Windows SDK omits the declaration for this ntdll export. FileRenameInfo
 * in SetFileInformationByHandle rejects a directory-relative destination. */
NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(HANDLE file, PIO_STATUS_BLOCK io,
                                             PVOID information, ULONG length,
                                             ULONG information_class);
enum {
  NT_FILE_RENAME_INFORMATION = 10,
  NT_FILE_RENAME_INFORMATION_EX = 65,
  NT_FILE_RENAME_REPLACE = 1,
  NT_FILE_RENAME_POSIX = 2
};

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

bool file_download_create_subfolder(const char *base_path, const char *name) {
  wchar_t child[128];
  if (!name[0] || strpbrk(name, "/\\:") || !strcmp(name, ".") || !strcmp(name, ".."))
    return false;
  int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1,
                                   child, _countof(child));
  DownloadPath path = {0};
  if (length <= 1 || !open_download_path(&path, base_path))
    return false;
  HANDLE directory = open_child(parent_handle(&path), child, (size_t)length - 1,
      FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF,
      FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  bool ok = directory != INVALID_HANDLE_VALUE && regular_object(directory, true);
  if (directory != INVALID_HANDLE_VALUE)
    close_file(directory);
  close_path(&path);
  return ok;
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

typedef union {
  TOKEN_USER user;
  unsigned char bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
} DownloadUser;

static bool read_download_user(DownloadUser *identity) {
  HANDLE token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
    return false;
  DWORD size;
  bool ok = GetTokenInformation(token, TokenUser, identity, sizeof(*identity), &size);
  close_file(token);
  return ok;
}

static bool owned_private_directory(HANDLE directory) {
  PSECURITY_DESCRIPTOR descriptor = NULL;
  PSID owner;
  PACL acl;
  if (GetSecurityInfo(directory, SE_FILE_OBJECT,
                      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, NULL, &acl, NULL, &descriptor) != ERROR_SUCCESS)
    return false;
  DownloadUser identity;
  DWORD revision;
  SECURITY_DESCRIPTOR_CONTROL control;
  bool ok = acl && owner && read_download_user(&identity) &&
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
  LocalFree(descriptor);
  return ok;
}

static bool private_directory_security(PSECURITY_DESCRIPTOR *security) {
  DownloadUser identity;
  wchar_t *sid;
  if (!read_download_user(&identity) ||
      !ConvertSidToStringSidW(identity.user.User.Sid, &sid))
    return false;
  /* An elevated token can default to group ownership. Name the user as
   * owner and grant that same SID access to the directory and its children. */
  wchar_t descriptor[512];
  int length = swprintf(descriptor, _countof(descriptor),
                        L"O:%lsD:P(A;OICI;FA;;;%ls)(A;OICI;FA;;;SY)", sid, sid);
  LocalFree(sid);
  if (length < 0 || (size_t)length >= _countof(descriptor)) {
    SetLastError(ERROR_BUFFER_OVERFLOW);
    return false;
  }
  return ConvertStringSecurityDescriptorToSecurityDescriptorW(
             descriptor, SDDL_REVISION_1, security, NULL) != 0;
}

static HANDLE open_private_directory(HANDLE parent, wchar_t *name, size_t length,
                                     ACCESS_MASK extra_access, ULONG share) {
  ACCESS_MASK access = extra_access | FILE_ADD_FILE | FILE_TRAVERSE |
                       FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE;
  HANDLE directory = open_child(parent, name, length, access, share,
                                FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT);
  if (directory == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) {
    PSECURITY_DESCRIPTOR security;
    if (!private_directory_security(&security))
      return INVALID_HANDLE_VALUE;
    directory = open_child_secure(parent, name, length, access, share,
        FILE_CREATE, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, security);
    DWORD error = GetLastError();
    LocalFree(security);
    if (directory == INVALID_HANDLE_VALUE) {
      if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS)
        directory = open_child(parent, name, length, access, share,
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

static HANDLE open_quarantine_directory(HANDLE parent) {
  wchar_t name[] = L".quarantine";
  return open_private_directory(parent, name, _countof(name) - 1, 0,
                                FILE_SHARE_READ | FILE_SHARE_WRITE);
}

static bool rename_child_with_policy(HANDLE file, HANDLE directory,
                                     const wchar_t *name, size_t length,
                                     bool replace) {
  union {
    FILE_RENAME_INFO info;
    ULONG flags;
    unsigned char bytes[sizeof(FILE_RENAME_INFO) + 256 * sizeof(wchar_t)];
  } rename = {0};
  if (replace)
    rename.flags = NT_FILE_RENAME_REPLACE | NT_FILE_RENAME_POSIX;
  rename.info.RootDirectory = directory;
  rename.info.FileNameLength = (DWORD)(length * sizeof(*name));
  memcpy(rename.bytes + offsetof(FILE_RENAME_INFO, FileName), name,
         rename.info.FileNameLength);
  IO_STATUS_BLOCK io;
  NTSTATUS status = NtSetInformationFile(file, &io, &rename,
      (ULONG)(offsetof(FILE_RENAME_INFO, FileName) + rename.info.FileNameLength),
      replace ? NT_FILE_RENAME_INFORMATION_EX : NT_FILE_RENAME_INFORMATION);
  if (status < 0) {
    SetLastError(RtlNtStatusToDosError(status));
    return false;
  }
  return true;
}

static bool rename_child(HANDLE file, HANDLE directory, const wchar_t *name,
                         size_t length) {
  return rename_child_with_policy(file, directory, name, length, false);
}

int file_download_move_owned(const char *from, const char *to,
                             const FileIdentity *identity) {
  DownloadPath source = {0}, destination = {0};
  int result = -1;
  if (identity && open_download_path(&source, from) &&
      open_download_path(&destination, to)) {
    FileIdentity parent;
    HANDLE directory = parent_handle(&destination);
    if (read_identity(parent_handle(&source), &parent) &&
        same_identity(directory, &parent)) {
      HANDLE file = open_output(&source, DELETE, 0, FILE_OPEN,
                                FILE_SYNCHRONOUS_IO_NONALERT, identity);
      if (file != INVALID_HANDLE_VALUE) {
        result = rename_child(file, directory, destination.leaf,
                              wcslen(destination.leaf)) ? 0 : -1;
        close_file(file);
      }
    }
  }
  close_path(&destination);
  close_path(&source);
  return result;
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

static FILE *read_stream(HANDLE handle, uint64_t *size) {
  if (handle == INVALID_HANDLE_VALUE)
    return NULL;
  LARGE_INTEGER length;
  if (!GetFileSizeEx(handle, &length)) {
    close_file(handle);
    return NULL;
  }
  int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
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

FILE *file_open_scratch(const char *destination) {
  DownloadPath path = {0};
  HANDLE parent;
  if (destination) {
    if (!open_download_path(&path, destination))
      return NULL;
    parent = parent_handle(&path);
  } else {
    wchar_t temp[MAX_PATH];
    DWORD length = GetTempPathW(_countof(temp), temp);
    if (!length || length >= _countof(temp))
      return NULL;
    parent = CreateFileW(temp, FILE_TRAVERSE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ |
                         FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (parent == INVALID_HANDLE_VALUE)
      return NULL;
    if (!regular_object(parent, true)) {
      close_file(parent);
      return NULL;
    }
  }
  HANDLE handle = INVALID_HANDLE_VALUE;
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    uint64_t nonce;
    wchar_t name[40];
    if (BCryptGenRandom(NULL, (PUCHAR)&nonce, sizeof(nonce),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
      break;
    int length = swprintf(name, _countof(name), L".cdm-response-%016llx",
                          (unsigned long long)nonce);
    if (length < 0)
      break;
    handle = open_child(parent, name, (size_t)length,
        GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, 0, FILE_CREATE,
        FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_DELETE_ON_CLOSE);
    if (handle != INVALID_HANDLE_VALUE || GetLastError() != ERROR_ALREADY_EXISTS)
      break;
  }
  if (destination)
    close_path(&path);
  else
    close_file(parent);
  if (handle == INVALID_HANDLE_VALUE)
    return NULL;
  int fd = _open_osfhandle((intptr_t)handle, _O_RDWR | _O_BINARY | _O_NOINHERIT);
  if (fd < 0) {
    close_file(handle);
    return NULL;
  }
  FILE *file = _fdopen(fd, "w+b");
  if (!file)
    _close(fd);
  return file;
}

const void *file_map_readonly(FILE *file, size_t size) {
  if (fflush(file) != 0)
    return NULL;
  HANDLE mapping = CreateFileMappingW((HANDLE)_get_osfhandle(_fileno(file)),
                                     NULL, PAGE_READONLY, 0, 0, NULL);
  if (!mapping)
    return NULL;
  const void *data = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size);
  close_file(mapping);
  return data;
}

void file_unmap_readonly(const void *data, size_t size) {
  (void)size;
  UnmapViewOfFile(data);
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
  return read_stream(handle, size);
}
HANDLE file_write_event_create(void) {
  return CreateEventW(NULL, TRUE, FALSE, NULL);
}

void file_write_event_close(HANDLE event) {
  if (event)
    close_file(event);
}

int file_pwrite_with_event(FileHandle file, const void *buffer, size_t size,
                           uint64_t offset, HANDLE event) {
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
  const unsigned char *bytes = buffer;
  while (size) {
    if (!event || !ResetEvent(event))
      return -1;
    OVERLAPPED operation = {
        .Offset = (DWORD)offset, .OffsetHigh = (DWORD)(offset >> 32), .hEvent = event};
    DWORD written = 0;
    BOOL ok = WriteFile(file->handle, bytes, (DWORD)size, &written, &operation);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
      ok = GetOverlappedResult(file->handle, &operation, &written, TRUE);
    if (!ok)
      return -1;
    if (!written) {
      SetLastError(ERROR_WRITE_FAULT);
      return -1;
    }
    bytes += written;
    offset += written;
    size -= written;
  }
  return 0;
}

int file_pwrite(FileHandle file, const void *buffer, size_t size, uint64_t offset) {
  HANDLE event = file_write_event_create();
  if (!event)
    return -1;
  int result = file_pwrite_with_event(file, buffer, size, offset, event);
  file_write_event_close(event);
  return result;
}

bool file_download_flush(FileHandle file) {
  return FlushFileBuffers(file->handle) != 0;
}

bool file_handle_flush(FileHandle file) {
  return file_download_flush(file);
}

bool file_download_handle_size(FileHandle file, uint64_t *size) {
  LARGE_INTEGER length;
  if (!GetFileSizeEx(file->handle, &length))
    return false;
  *size = (uint64_t)length.QuadPart;
  return true;
}

bool file_handle_size(FileHandle file, uint64_t *size) {
  return file_download_handle_size(file, size);
}

bool file_handle_resize(FileHandle file, uint64_t size) {
  if (size > INT64_MAX) {
    SetLastError(ERROR_ARITHMETIC_OVERFLOW);
    return false;
  }
  FILE_END_OF_FILE_INFO end = {.EndOfFile.QuadPart = (LONGLONG)size};
  return SetFileInformationByHandle(file->handle, FileEndOfFileInfo, &end, sizeof(end)) != 0;
}

static bool set_sparse_overlapped(FileHandle file, bool sparse) {
  OVERLAPPED operation = {.hEvent = file_write_event_create()};
  if (!operation.hEvent)
    return false;
  FILE_SET_SPARSE_BUFFER setting = {.SetSparse = sparse};
  DWORD transferred;
  BOOL ok = DeviceIoControl(file->handle, FSCTL_SET_SPARSE, &setting,
                            sizeof(setting), NULL, 0, &transferred, &operation);
  if (!ok && GetLastError() == ERROR_IO_PENDING)
    ok = GetOverlappedResult(file->handle, &operation, &transferred, TRUE);
  file_write_event_close(operation.hEvent);
  return ok != 0;
}

bool file_handle_preallocate(FileHandle file, uint64_t size) {
  if (!size)
    return true;
  if (size > INT64_MAX) {
    SetLastError(ERROR_ARITHMETIC_OVERFLOW);
    return false;
  }
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  if (getenv("CDM_TEST_DISK_FULL_ALLOCATE")) {
    SetLastError(ERROR_DISK_FULL);
    return false;
  }
#endif
  uint64_t existing;
  if (!file_handle_size(file, &existing))
    return false;
  if (existing >= size)
    return true;
  FILE_BASIC_INFO attributes;
  if (existing == 0) {
    if (!GetFileInformationByHandleEx(file->handle, FileBasicInfo, &attributes,
                                      sizeof(attributes)))
      return false;
    if ((attributes.FileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) &&
        !set_sparse_overlapped(file, false))
      return false;
  }
  FILE_ALLOCATION_INFO allocation = {.AllocationSize.QuadPart = (LONGLONG)size};
  if (!SetFileInformationByHandle(file->handle, FileAllocationInfo, &allocation,
                                  sizeof(allocation))) {
    DWORD error = GetLastError();
    if (error != ERROR_INVALID_FUNCTION && error != ERROR_NOT_SUPPORTED)
      return false;
  }
  return file_handle_resize(file, size);
}

uint64_t file_handle_allocated_size(FileHandle file) {
  FILE_STANDARD_INFO info;
  return GetFileInformationByHandleEx(file->handle, FileStandardInfo, &info,
                                      sizeof(info)) && info.AllocationSize.QuadPart > 0
             ? (uint64_t)info.AllocationSize.QuadPart : 0;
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

int file_download_owned_status(const char *path, const FileIdentity *identity,
                               uint64_t *size) {
  uint64_t length;
  if (file_download_size_owned(path, identity, &length)) {
    if (size)
      *size = length;
    return 1;
  }
  DWORD error = GetLastError();
  return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 0 : -1;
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

struct MediaStage {
  DownloadPath reservation;
  HANDLE directory, lock;
  wchar_t *name;
  char path[IPC_MAX_PATH_LEN];
};

static int media_file_error(void) {
  DWORD error = GetLastError();
  return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? -2 : -1;
}

static MediaStage *media_stage_open_directory(uint32_t job, const char *reservation,
                                             const FileIdentity *identity,
                                             bool create) {
  if (!job || !reservation || !identity) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return NULL;
  }
  MediaStage *stage = calloc(1, sizeof(*stage));
  if (!stage) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return NULL;
  }
  stage->directory = stage->lock = INVALID_HANDLE_VALUE;
  if (!open_download_path(&stage->reservation, reservation)) {
    free(stage);
    return NULL;
  }
  char name[64];
  int prefix = snprintf(name, sizeof(name), ".cdm-media-%u-", job);
  for (size_t i = 0; i < sizeof(identity->id); ++i)
    snprintf(name + prefix + i * 2, 3, "%02x", (unsigned)identity->id[i]);
  stage->name = file_wide_path(name);
  const char *leaf = reservation + strlen(reservation);
  while (leaf > reservation && leaf[-1] != '\\' && leaf[-1] != '/')
    --leaf;
  int length = snprintf(stage->path, sizeof(stage->path), "%.*s%s",
                        (int)(leaf - reservation), reservation, name);
  if (stage->name && length > 0 && (size_t)length < sizeof(stage->path)) {
    if (create) {
      stage->directory = open_private_directory(parent_handle(&stage->reservation),
          stage->name, wcslen(stage->name), FILE_LIST_DIRECTORY,
          FILE_SHARE_READ | FILE_SHARE_WRITE);
    } else {
      stage->directory = open_child(parent_handle(&stage->reservation), stage->name,
          wcslen(stage->name), FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_TRAVERSE | FILE_READ_ATTRIBUTES |
          READ_CONTROL | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
          FILE_OPEN, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      if (stage->directory != INVALID_HANDLE_VALUE &&
          (!regular_object(stage->directory, true) ||
           !owned_private_directory(stage->directory))) {
        close_file(stage->directory);
        stage->directory = INVALID_HANDLE_VALUE;
        SetLastError(ERROR_ACCESS_DENIED);
      }
    }
    if (stage->directory != INVALID_HANDLE_VALUE) {
      wchar_t lock_name[] = L".lock";
      stage->lock = open_child(stage->directory, lock_name, _countof(lock_name) - 1,
          FILE_READ_ATTRIBUTES | FILE_WRITE_DATA | DELETE | SYNCHRONIZE, 0,
          FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
      if (stage->lock != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER size;
        if (regular_object(stage->lock, false) && GetFileSizeEx(stage->lock, &size) &&
            size.QuadPart == 0)
          return stage;
        SetLastError(ERROR_FILE_INVALID);
      }
    }
  } else {
    SetLastError(ERROR_FILENAME_EXCED_RANGE);
  }
  media_stage_close(stage);
  return NULL;
}

MediaStage *media_stage_reopen(uint32_t job, const char *reservation,
                             const FileIdentity *identity) {
  return media_stage_open_directory(job, reservation, identity, true);
}

MediaStage *media_stage_reopen_existing(uint32_t job, const char *reservation,
                                        const FileIdentity *identity) {
  return media_stage_open_directory(job, reservation, identity, false);
}

MediaStage *media_stage_open(uint32_t job, const char *reservation,
                             const FileIdentity *identity) {
  uint64_t size;
  if (!reservation || !identity ||
      !file_download_size_owned(reservation, identity, &size))
    return NULL;
  if (size != 0) {
    SetLastError(ERROR_FILE_INVALID);
    return NULL;
  }
  return media_stage_reopen(job, reservation, identity);
}

void media_stage_close(MediaStage *stage) {
  if (!stage)
    return;
  if (stage->lock != INVALID_HANDLE_VALUE)
    close_file(stage->lock);
  if (stage->directory != INVALID_HANDLE_VALUE)
    close_file(stage->directory);
  close_path(&stage->reservation);
  free(stage->name);
  free(stage);
}

bool media_stage_discard_empty(MediaStage *stage) {
  FileIdentity identity;
  if (!stage || stage->lock == INVALID_HANDLE_VALUE ||
      !read_identity(stage->directory, &identity) || !delete_open_file(stage->lock))
    return false;
  close_file(stage->lock);
  close_file(stage->directory);
  stage->lock = stage->directory = INVALID_HANDLE_VALUE;
  /* A competing opener pins the directory without delete sharing. If one
   * arrived after we released the lock, let it keep the directory. */
  HANDLE directory = open_child(parent_handle(&stage->reservation), stage->name,
      wcslen(stage->name), FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE, 0,
      FILE_OPEN, FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
  if (directory == INVALID_HANDLE_VALUE)
    return false;
  bool removed = regular_object(directory, true) && same_identity(directory, &identity) &&
                 delete_open_file(directory);
  close_file(directory);
  return removed;
}

bool media_stage_visit(MediaStage *stage, void (*visit)(const char *, void *),
                       void *context) {
  union {
    FILE_ID_BOTH_DIR_INFO entry;
    unsigned char bytes[8192];
  } buffer;
  FILE_INFO_BY_HANDLE_CLASS info = FileIdBothDirectoryRestartInfo;
  while (GetFileInformationByHandleEx(stage->directory, info,
                                      buffer.bytes, sizeof(buffer.bytes))) {
    info = FileIdBothDirectoryInfo;
    unsigned char *next = buffer.bytes;
    for (;;) {
      const FILE_ID_BOTH_DIR_INFO *entry = (const FILE_ID_BOTH_DIR_INFO *)next;
      size_t length = entry->FileNameLength / sizeof(wchar_t);
      if (length < MEDIA_STAGE_NAME_MAX) {
        char name[MEDIA_STAGE_NAME_MAX];
        size_t i = 0;
        for (; i < length && entry->FileName[i] < 128; ++i)
          name[i] = (char)entry->FileName[i];
        if (i == length) {
          name[length] = 0;
          visit(name, context);
        }
      }
      if (!entry->NextEntryOffset)
        break;
      next += entry->NextEntryOffset;
    }
  }
  return GetLastError() == ERROR_NO_MORE_FILES;
}

static HANDLE open_stage_file(MediaStage *stage, const char *name,
                              ACCESS_MASK access, ULONG share, ULONG disposition,
                              ULONG options, const FileIdentity *expected) {
  wchar_t *wide = name ? file_wide_path(name) : NULL;
  size_t length = wide ? wcslen(wide) : 0;
  HANDLE file = INVALID_HANDLE_VALUE;
  if (!stage || !length || strlen(name) >= MEDIA_STAGE_NAME_MAX ||
      !valid_component(wide, length) || wcspbrk(wide, L"\\/")) {
    SetLastError(ERROR_INVALID_NAME);
  } else {
    file = open_child(stage->directory, wide, length,
        access | FILE_READ_ATTRIBUTES | SYNCHRONIZE, share, disposition,
        options | FILE_NON_DIRECTORY_FILE);
    if (file != INVALID_HANDLE_VALUE &&
        (!regular_object(file, false) || !same_identity(file, expected))) {
      close_file(file);
      file = INVALID_HANDLE_VALUE;
    }
  }
  free(wide);
  return file;
}

int media_stage_create(MediaStage *stage, const char *name, FileIdentity *identity) {
  if (!identity)
    return -1;
  HANDLE file = open_stage_file(stage, name, GENERIC_WRITE | DELETE,
                                0, FILE_CREATE, FILE_SYNCHRONOUS_IO_NONALERT, NULL);
  if (file == INVALID_HANDLE_VALUE)
    return media_file_error();
  bool ok = read_identity(file, identity);
  if (!ok)
    delete_open_file(file);
  close_file(file);
  return ok ? 0 : -1;
}

int media_stage_create_recorded(MediaStage *stage, const char *name,
                                const char *record, const FileIdentity *expected,
                                FileIdentity *identity) {
  HANDLE file = open_stage_file(stage, name, GENERIC_WRITE | DELETE, 0,
                                FILE_CREATE, FILE_SYNCHRONOUS_IO_NONALERT, NULL);
  if (file == INVALID_HANDLE_VALUE)
    return media_file_error();
  FILE_DISPOSITION_INFO disposition = {.DeleteFile = TRUE};
  FileIdentity record_identity;
  bool ok = SetFileInformationByHandle(file, FileDispositionInfo,
                                       &disposition, sizeof(disposition)) &&
            read_identity(file, identity) &&
            media_stage_write_journal(stage, record, expected,
                                      identity, sizeof(*identity), &record_identity) == 0;
  if (ok) {
    disposition.DeleteFile = FALSE;
    ok = SetFileInformationByHandle(file, FileDispositionInfo,
                                     &disposition, sizeof(disposition)) != 0;
  }
  if (!ok)
    (void)delete_open_file(file);
  close_file(file);
  return ok ? 0 : -1;
}

FileHandle media_stage_open_owned(MediaStage *stage, const char *name,
                                  const FileIdentity *identity) {
  if (!identity)
    return INVALID_FILE_HANDLE;
  FileHandle file = calloc(1, sizeof(*file));
  if (!file) {
    SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    return INVALID_FILE_HANDLE;
  }
  file->handle = open_stage_file(stage, name, GENERIC_WRITE, FILE_SHARE_READ,
                                  FILE_OPEN, 0, identity);
  if (file->handle != INVALID_HANDLE_VALUE)
    return file;
  free(file);
  return INVALID_FILE_HANDLE;
}

FILE *media_stage_read_owned(MediaStage *stage, const char *name,
                             const FileIdentity *identity, uint64_t *size) {
  if (!identity || !size)
    return NULL;
  return read_stream(open_stage_file(stage, name, GENERIC_READ, FILE_SHARE_READ,
                     FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, identity), size);
}

FILE *media_stage_read_journal(MediaStage *stage, const char *name,
                               FileIdentity *identity, uint64_t *size) {
  if (!identity || !size)
    return NULL;
  HANDLE file = open_stage_file(stage, name, GENERIC_READ, FILE_SHARE_READ,
      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL);
  if (file == INVALID_HANDLE_VALUE)
    return NULL;
  if (!read_identity(file, identity)) {
    close_file(file);
    return NULL;
  }
  return read_stream(file, size);
}

bool media_stage_resize(FileHandle file, uint64_t size) {
  if (!file || size > INT64_MAX) {
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
  }
  return (!size || set_sparse_overlapped(file, true)) && file_handle_resize(file, size);
}

int media_stage_remove_owned(MediaStage *stage, const char *name,
                             const FileIdentity *identity) {
  if (!identity)
    return -1;
  HANDLE file = open_stage_file(stage, name, DELETE, 0,
      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, identity);
  if (file == INVALID_HANDLE_VALUE)
    return -1;
  bool ok = delete_open_file(file);
  close_file(file);
  return ok ? 0 : -1;
}

bool media_stage_file_path(MediaStage *stage, const char *name,
                           const FileIdentity *identity, char *out, size_t size) {
  if (!identity || !out || !size)
    return false;
  HANDLE file = open_stage_file(stage, name, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, identity);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  close_file(file);
  int length = snprintf(out, size, "%s\\%s", stage->path, name);
  return length > 0 && (size_t)length < size && length < IPC_MAX_PATH_LEN;
}

FileHandle media_stage_guard_tool_file(MediaStage *stage, const char *name,
                                       const FileIdentity *identity, bool writable) {
  if (!identity)
    return INVALID_FILE_HANDLE;
  FileHandle file = calloc(1, sizeof(*file));
  if (!file)
    return INVALID_FILE_HANDLE;
  file->handle = open_stage_file(stage, name, 0,
      writable ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ,
      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, identity);
  if (file->handle != INVALID_HANDLE_VALUE)
    return file;
  free(file);
  return INVALID_FILE_HANDLE;
}

int media_stage_write_journal(MediaStage *stage, const char *name,
                              const FileIdentity *expected, const void *data,
                              size_t size, FileIdentity *identity) {
  wchar_t *wide = name ? file_wide_path(name) : NULL;
  size_t length = wide ? wcslen(wide) : 0;
  if (!stage || !length || strlen(name) >= MEDIA_STAGE_NAME_MAX ||
      wcspbrk(wide, L"\\/") || !valid_component(wide, length) ||
      !identity || size > MAXDWORD || (!data && size)) {
    free(wide);
    SetLastError(ERROR_INVALID_PARAMETER);
    return -1;
  }
  HANDLE old = INVALID_HANDLE_VALUE;
  if (expected) {
    old = open_stage_file(stage, name, 0, FILE_SHARE_READ,
                         FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, expected);
    if (old == INVALID_HANDLE_VALUE) {
      free(wide);
      return -1;
    }
  }
  uint64_t nonce;
  HANDLE temp = INVALID_HANDLE_VALUE;
  if (BCryptGenRandom(NULL, (PUCHAR)&nonce, sizeof(nonce),
                       BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0) {
    char temporary[32];
    snprintf(temporary, sizeof(temporary), ".journal-%016llx",
             (unsigned long long)nonce);
    temp = open_stage_file(stage, temporary, GENERIC_WRITE | DELETE, 0,
                            FILE_CREATE, FILE_SYNCHRONOUS_IO_NONALERT, NULL);
  }
  int result = -1;
  if (temp != INVALID_HANDLE_VALUE) {
    DWORD written;
    FileIdentity actual;
    if (WriteFile(temp, data, (DWORD)size, &written, NULL) && written == size &&
        FlushFileBuffers(temp) && read_identity(temp, &actual)) {
      if (rename_child_with_policy(temp, stage->directory, wide, length, expected != NULL)) {
        *identity = actual;
        result = 0;
      } else {
        result = media_file_error();
      }
    }
    if (result != 0)
      delete_open_file(temp);
    close_file(temp);
  }
  if (old != INVALID_HANDLE_VALUE)
    close_file(old);
  free(wide);
  return result;
}

static bool same_stage_parent(MediaStage *stage, const DownloadPath *path) {
  FileIdentity parent;
  return read_identity(parent_handle(&stage->reservation), &parent) &&
         same_identity(parent_handle(path), &parent);
}

bool media_stage_public_path_allowed(MediaStage *stage, const char *public_path) {
  DownloadPath path = {0};
  if (!stage || !open_download_path(&path, public_path))
    return false;
  bool same_parent = same_stage_parent(stage, &path);
  close_path(&path);
  return same_parent;
}

int media_stage_move(MediaStage *stage, const char *name, const char *public_path,
                     const FileIdentity *identity, bool publish) {
  if (!stage || !name || !identity)
    return -1;
  DownloadPath path = {0};
  if (!open_download_path(&path, public_path))
    return -1;
  int result = -1;
  wchar_t *wide = file_wide_path(name);
  size_t length = wide ? wcslen(wide) : 0;
  if (length && strlen(name) < MEDIA_STAGE_NAME_MAX &&
      !wcspbrk(wide, L"\\/") && valid_component(wide, length) &&
      same_stage_parent(stage, &path)) {
    HANDLE file = publish
        ? open_stage_file(stage, name, DELETE, 0, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, identity)
        : open_output(&path, DELETE, 0, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, identity);
    if (file != INVALID_HANDLE_VALUE) {
      result = (publish
          ? rename_child(file, parent_handle(&path), path.leaf, wcslen(path.leaf))
          : rename_child(file, stage->directory, wide, length)) ? 0 : media_file_error();
      close_file(file);
    }
  } else {
    SetLastError(ERROR_INVALID_NAME);
  }
  free(wide);
  close_path(&path);
  return result;
}
