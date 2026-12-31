// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "file_io.h"
#include "../utils/log.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const void *data;
  size_t length;
} FileBytes;

static bool write_bytes(FILE *file, void *context) {
  const FileBytes *bytes = context;
  return bytes->length == 0 ||
         fwrite(bytes->data, 1, bytes->length, file) == bytes->length;
}

bool file_write_replace(const char *path, const void *data, size_t length) {
  FileBytes bytes = {data, length};
  return file_write_replace_stream(path, write_bytes, &bytes);
}

char *file_read_bounded(const char *path, size_t limit) {
  size_t length;
  return file_read_bounded_sized(path, limit, &length);
}

bool file_download_partial_path(const char *dest, uint32_t id, char *out,
                                size_t capacity) {
  const char *leaf = strrchr(dest, '/');
#ifdef _WIN32
  const char *backslash = strrchr(dest, '\\');
  if (backslash && (!leaf || backslash > leaf))
    leaf = backslash;
#endif
  int prefix = leaf ? (int)(leaf + 1 - dest) : 0;
  int written = snprintf(out, capacity, "%.*s.cdm-%u.cdm.part", prefix, dest, id);
  if (written > 0 && (size_t)written < capacity &&
#ifdef _WIN32
      _stricmp(out, dest) == 0)
#else
      strcmp(out, dest) == 0)
#endif
    written = snprintf(out, capacity, "%.*s.cdm-%u-transfer.cdm.part",
                       prefix, dest, id);
  return written > 0 && (size_t)written < capacity;
}

/* POSIX implementation */
#ifndef _WIN32

#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <string.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;

int file_ensure_directory(const char *path) {
  if (!path || path[0] == '\0')
    return -1;

  char temp[1024];
  strncpy(temp, path, sizeof(temp) - 1);
  temp[sizeof(temp) - 1] = '\0';

  size_t len = strlen(temp);
  for (size_t i = 1; i < len; i++) {
    if (temp[i] == '/') {
      temp[i] = '\0';
      if (mkdir(temp, 0755) != 0 && errno != EEXIST)
        return -1;
      temp[i] = '/';
    }
  }
  if (mkdir(temp, 0755) != 0 && errno != EEXIST)
    return -1;
  return 0;
}

static void ensure_parent_dirs_exist(const char *path) {
  char temp[1024];
  strncpy(temp, path, sizeof(temp) - 1);
  temp[sizeof(temp) - 1] = '\0';
  char *dir = dirname(temp);
  if (dir && strcmp(dir, ".") != 0 && strcmp(dir, "/") != 0)
    file_ensure_directory(dir);
}

int file_preallocate(const char *path, uint64_t total_size) {
  ensure_parent_dirs_exist(path);

  /* Create the file exclusively; fail if it already exists or is a symlink. */
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
  if (fd < 0) {
    LOG_ERROR("file_preallocate: open('%s') failed: %s", path, strerror(errno));
    return (errno == EEXIST) ? -2 : -1;
  }

  if (!file_handle_preallocate(fd, total_size)) {
    int error = errno;
    close(fd);
    unlink(path);
    errno = error;
    return -1;
  }
  close(fd);
  LOG_INFO("reserved %llu bytes at '%s'", (unsigned long long)total_size, path);
  return 0;
}

int file_preallocate_reserved(const char *path, uint64_t total_size) {
  int fd = open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return -1;
  struct stat st;
  int rc = -1;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0 &&
      file_handle_preallocate(fd, total_size))
    rc = 0;
  close(fd);
  return rc;
}

FileHandle file_open_rw(const char *path) {
  int fd = open(path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK, 0644);
  if (fd < 0) {
    LOG_ERROR("open('%s') failed: %s", path, strerror(errno));
    return INVALID_FILE_HANDLE;
  }

  /* Ensure it’s a regular file (not a symlink or device). */
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    LOG_ERROR("'%s' is not a regular file", path);
    close(fd);
    return INVALID_FILE_HANDLE;
  }
  return fd;
}

int file_pwrite(FileHandle fd, const void *buf, size_t n, uint64_t offset) {
  if (offset > INT64_MAX || n > (uint64_t)INT64_MAX - offset) {
    errno = EOVERFLOW;
    return -1;
  }
  const unsigned char *bytes = buf;
  while (n) {
    size_t requested = n > SSIZE_MAX ? SSIZE_MAX : n;
    ssize_t written = pwrite(fd, bytes, requested, (off_t)offset);
    if (written < 0 && errno == EINTR)
      continue;
    if (written <= 0) {
      if (written == 0)
        errno = EIO;
      return -1;
    }
    bytes += written;
    offset += (uint64_t)written;
    n -= (size_t)written;
  }
  return 0;
}

bool file_handle_flush(FileHandle file) {
  int result;
  do {
    result = fsync(file);
  } while (result != 0 && errno == EINTR);
  return result == 0;
}

bool file_handle_identity(FileHandle file, FileIdentity *identity) {
  struct stat st;
  if (fstat(file, &st) != 0 || !S_ISREG(st.st_mode))
    return false;
  *identity = (FileIdentity){(uint64_t)st.st_dev, (uint64_t)st.st_ino};
  return true;
}

bool file_handle_size(FileHandle file, uint64_t *size) {
  struct stat st;
  if (fstat(file, &st) != 0 || st.st_size < 0)
    return false;
  *size = (uint64_t)st.st_size;
  return true;
}

bool file_handle_resize(FileHandle file, uint64_t size) {
  off_t length = (off_t)size;
  if (length < 0 || (uint64_t)length != size) {
    errno = EOVERFLOW;
    return false;
  }
  int result;
  do {
    result = ftruncate(file, length);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

bool file_handle_preallocate(FileHandle file, uint64_t size) {
  if (!size)
    return true;
  off_t length = (off_t)size;
  if (length <= 0 || (uint64_t)length != size) {
    errno = EOVERFLOW;
    return false;
  }
  int error;
  do {
    error = posix_fallocate(file, 0, length);
  } while (error == EINTR);
  if (!error)
    return true;
  /* glibc's emulation can report EBADF on a write-only descriptor. The
   * checked resize still rejects a descriptor that cannot be written. */
  if (error == EOPNOTSUPP || error == ENOSYS || error == EINVAL || error == EBADF) {
    uint64_t existing;
    return file_handle_size(file, &existing) &&
           (existing >= size || file_handle_resize(file, size));
  }
  errno = error;
  return false;
}

uint64_t file_handle_allocated_size(FileHandle file) {
  struct stat st;
  return fstat(file, &st) == 0 && st.st_blocks > 0
             ? (uint64_t)st.st_blocks * 512 : 0;
}

int file_download_owned_status(const char *path, const FileIdentity *identity,
                               uint64_t *size) {
  struct stat st;
  if (lstat(path, &st) != 0)
    return errno == ENOENT ? 0 : -1;
  if (!identity || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      identity->device != (uint64_t)st.st_dev ||
      identity->inode != (uint64_t)st.st_ino) {
    errno = ESTALE;
    return -1;
  }
  if (size)
    *size = (uint64_t)st.st_size;
  return 1;
}

int file_download_remove_owned(const char *path, const FileIdentity *identity) {
  return file_download_owned_status(path, identity, NULL) == 1 ? unlink(path) : -1;
}

int file_download_move_owned(const char *from, const char *to,
                             const FileIdentity *identity) {
  const char *source = strrchr(from, '/');
  const char *target = strrchr(to, '/');
  size_t source_prefix = source ? (size_t)(source + 1 - from) : 0;
  size_t target_prefix = target ? (size_t)(target + 1 - to) : 0;
  if (source_prefix != target_prefix || strncmp(from, to, source_prefix) != 0) {
    errno = EXDEV;
    return -1;
  }
  char parent[1024];
  int length = snprintf(parent, sizeof(parent), "%s", to);
  if (length < 0 || (size_t)length >= sizeof(parent))
    return -1;
  int directory = open(dirname(parent), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (directory < 0)
    return -1;
  struct stat st;
  int result = fstatat(directory, from + source_prefix, &st, AT_SYMLINK_NOFOLLOW);
  if (result == 0) {
    if (S_ISREG(st.st_mode) && identity->device == (uint64_t)st.st_dev &&
        identity->inode == (uint64_t)st.st_ino) {
      result = renameat2(directory, from + source_prefix, directory,
                         to + target_prefix, RENAME_NOREPLACE);
    } else {
      errno = ESTALE;
      result = -1;
    }
  }
  if (result == 0 && !file_handle_flush(directory))
    result = -1;
  int error = errno;
  close(directory);
  errno = error;
  return result;
}

FILE *file_open_scratch(const char *destination) {
  FILE *file;
  if (destination) {
    char path[1100];
    int count = snprintf(path, sizeof(path), "%s.cdm-response-XXXXXX", destination);
    if (count < 0 || (size_t)count >= sizeof(path))
      return NULL;
    int fd = mkstemp(path);
    if (fd < 0)
      return NULL;
    file = unlink(path) == 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) != -1
        ? fdopen(fd, "w+b") : NULL;
    if (!file)
      close(fd);
  } else {
    file = tmpfile();
    if (file && fcntl(fileno(file), F_SETFD, FD_CLOEXEC) == -1) {
      fclose(file);
      return NULL;
    }
  }
  return file;
}

const void *file_map_readonly(FILE *file, size_t size) {
  if (fflush(file) != 0)
    return NULL;
  void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fileno(file), 0);
  return data == MAP_FAILED ? NULL : data;
}

void file_unmap_readonly(const void *data, size_t size) {
  munmap((void *)data, size);
}

uint64_t file_get_size(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) {
    LOG_WARN("stat('%s') failed: %s", path, strerror(errno));
    return 0;
  }
  return (uint64_t)st.st_size;
}

void file_close(FileHandle fd) { close(fd); }

bool file_trash(const char *path) {
  struct stat st;
  if (lstat(path, &st) != 0) return errno == ENOENT;
  if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) return false;
  char absolute[PATH_MAX];
  if (!file_absolute_path(path, absolute, sizeof(absolute))) return false;
  char *args[] = {"gio", "trash", "--", absolute, NULL};
  pid_t pid;
  if (posix_spawnp(&pid, "gio", NULL, NULL, args, environ) != 0) return false;
  int status;
  pid_t finished;
  do {
    finished = waitpid(pid, &status, 0);
  } while (finished < 0 && errno == EINTR);
  return finished == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int file_remove(const char *path) { return unlink(path); }
FILE *file_fopen(const char *path, const char *mode) { return fopen(path, mode); }
int file_rename(const char *from, const char *to) { return rename(from, to); }
bool file_stdin_is_terminal(void) { return isatty(STDIN_FILENO) != 0; }
bool file_path_exists(const char *path) { return access(path, F_OK) == 0; }

bool file_resolve_existing(const char *path, char *out, size_t out_size) {
  char *full = realpath(path, NULL);
  bool fits = full && strlen(full) < out_size;
  if (fits)
    memcpy(out, full, strlen(full) + 1);
  free(full);
  return fits;
}

bool file_absolute_path(const char *path, char *out, size_t out_size) {
  if (!path || !*path || !out_size)
    return false;
  size_t offset = 0;
  if (path[0] != '/') {
    if (!getcwd(out, out_size))
      return false;
    offset = strlen(out);
  }
  int written = snprintf(out + offset, out_size - offset, "%s%s",
                         offset && out[offset - 1] != '/' ? "/" : "", path);
  return written >= 0 && (size_t)written < out_size - offset;
}

char *file_read_bounded_sized(const char *path, size_t limit, size_t *length) {
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return NULL;
  struct stat info;
  char *data = NULL;
  if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
      (uintmax_t)info.st_size <= limit && (uintmax_t)info.st_size < SIZE_MAX) {
    size_t size = (size_t)info.st_size;
    data = malloc(size + 1);
    if (data) {
      size_t offset = 0;
      while (offset < size) {
        ssize_t count = read(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR)
          continue;
        if (count <= 0)
          break;
        offset += (size_t)count;
      }
      if (offset == size) {
        data[size] = '\0';
        *length = size;
      } else {
        free(data);
        data = NULL;
      }
    }
  }
  int saved_errno = errno;
  close(fd);
  errno = saved_errno;
  return data;
}

static void sync_parent(char *path) {
  int parent = open(dirname(path), O_RDONLY | O_CLOEXEC);
  if (parent >= 0) {
    (void)fsync(parent);
    close(parent);
  }
}

static int open_private_sibling(const char *path, char *temporary, size_t size) {
  if (!path || !*path)
    return -1;
  int count = snprintf(temporary, size, "%s.tmp.XXXXXX", path);
  return count >= 0 && (size_t)count < size ? mkstemp(temporary) : -1;
}

bool file_write_replace_stream(const char *path, bool (*writer)(FILE *, void *),
                               void *context) {
  char temporary[4096];
  int fd = open_private_sibling(path, temporary, sizeof(temporary));
  if (fd < 0)
    return false;
  FILE *file = fchmod(fd, 0600) == 0 ? fdopen(fd, "wb") : NULL;
  bool ok = file && writer(file, context) && fflush(file) == 0 && fsync(fd) == 0;
  if (file) {
    if (fclose(file) != 0)
      ok = false;
  } else {
    close(fd);
  }
  if (ok)
    ok = rename(temporary, path) == 0;
  if (!ok)
    unlink(temporary);
  else
    sync_parent(temporary);
  return ok;
}

int file_write_new_path(const char *path, bool (*writer)(const char *, void *),
                        void *context) {
  char temporary[4096];
  int fd = open_private_sibling(path, temporary, sizeof(temporary));
  if (fd < 0)
    return -1;
  int result = -1;
  if (close(fd) == 0 && writer(temporary, context)) {
    if (link(temporary, path) == 0)
      result = 0;
    else if (errno == EEXIST)
      result = -2;
  }
  unlink(temporary);
  if (result == 0)
    sync_parent(temporary);
  return result;
}

/* Windows implementation */
#else

#define WIN32_LEAN_AND_MEAN
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <share.h>
#include <sddl.h>
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <bcrypt.h>
#include <wchar.h>
#include "file_io_windows.h"

wchar_t *file_wide_path(const char *path) {
  if (!path || !*path)
    return NULL;
  int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                                   NULL, 0);
  if (!length)
    return NULL;
  wchar_t *wide = malloc((size_t)length * sizeof(*wide));
  if (!wide)
    return NULL;
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide,
                           length)) {
    free(wide);
    return NULL;
  }
  return wide;
}

bool file_trash(const char *path) {
  wchar_t *wide = file_wide_path(path);
  if (!wide) return false;
  DWORD attrs = GetFileAttributesW(wide);
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    DWORD error = GetLastError();
    free(wide);
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
  }
  if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
    free(wide);
    return false;
  }
  HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  IFileOperation *operation = NULL;
  IShellItem *item = NULL;
  HRESULT hr = init;
  if (SUCCEEDED(hr))
    hr = CoCreateInstance(&CLSID_FileOperation, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IFileOperation, (void **)&operation);
  if (SUCCEEDED(hr))
    hr = operation->lpVtbl->SetOperationFlags(operation,
        FOFX_RECYCLEONDELETE | FOF_WANTNUKEWARNING | FOF_NO_CONNECTED_ELEMENTS |
        FOF_NO_UI | FOFX_EARLYFAILURE);
  if (SUCCEEDED(hr))
    hr = SHCreateItemFromParsingName(wide, NULL, &IID_IShellItem, (void **)&item);
  if (SUCCEEDED(hr))
    hr = operation->lpVtbl->DeleteItem(operation, item, NULL);
  if (SUCCEEDED(hr))
    hr = operation->lpVtbl->PerformOperations(operation);
  BOOL aborted = TRUE;
  if (SUCCEEDED(hr))
    hr = operation->lpVtbl->GetAnyOperationsAborted(operation, &aborted);
  if (item) item->lpVtbl->Release(item);
  if (operation) operation->lpVtbl->Release(operation);
  if (SUCCEEDED(init)) CoUninitialize();
  free(wide);
  return SUCCEEDED(hr) && !aborted;
}

int file_remove(const char *path) {
  wchar_t *wide = file_wide_path(path);
  if (!wide) {
    errno = EINVAL;
    return -1;
  }
  DWORD error = DeleteFileW(wide) ? ERROR_SUCCESS : GetLastError();
  free(wide);
  if (error == ERROR_SUCCESS)
    return 0;
  switch (error) {
  case ERROR_FILE_NOT_FOUND:
  case ERROR_PATH_NOT_FOUND:
    errno = ENOENT;
    break;
  case ERROR_ACCESS_DENIED:
  case ERROR_SHARING_VIOLATION:
    errno = EACCES;
    break;
  default:
    errno = EIO;
    break;
  }
  return -1;
}

FILE *file_fopen(const char *path, const char *mode) {
  wchar_t *wide_path = file_wide_path(path);
  wchar_t *wide_mode = file_wide_path(mode);
  FILE *file = NULL;
  int error = EINVAL;
  if (wide_path && wide_mode) {
    /* Diagnostics can read a log while the daemon holds it open for append. */
    file = _wfsopen(wide_path, wide_mode, _SH_DENYNO);
    error = errno;
  }
  free(wide_mode);
  free(wide_path);
  if (!file)
    errno = error;
  return file;
}

int file_rename(const char *from, const char *to) {
  wchar_t *wide_from = file_wide_path(from);
  wchar_t *wide_to = file_wide_path(to);
  int result = -1;
  if (wide_from && wide_to)
    result = _wrename(wide_from, wide_to);
  else
    errno = EINVAL;
  free(wide_to);
  free(wide_from);
  return result;
}

bool file_stdin_is_terminal(void) {
  int fd = _fileno(stdin);
  DWORD mode;
  return fd >= 0 && GetConsoleMode((HANDLE)_get_osfhandle(fd), &mode) != 0;
}

bool file_path_exists(const char *path) {
  wchar_t *wide = file_wide_path(path);
  if (!wide)
    return false;
  bool exists = GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
  free(wide);
  return exists;
}

bool file_resolve_existing(const char *path, char *out, size_t out_size) {
  wchar_t *wide = file_wide_path(path);
  if (!wide || !out_size) {
    free(wide);
    return false;
  }
  HANDLE file = CreateFileW(wide, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  free(wide);
  if (file == INVALID_HANDLE_VALUE)
    return false;
  DWORD capacity = GetFinalPathNameByHandleW(file, NULL, 0, VOLUME_NAME_DOS);
  wchar_t *full = capacity && capacity <= 32768
                       ? malloc((size_t)capacity * sizeof(*full))
                       : NULL;
  DWORD length = full ? GetFinalPathNameByHandleW(file, full, capacity,
                                                 VOLUME_NAME_DOS) : 0;
  CloseHandle(file);
  /* Strip the extended prefix only for a local drive path. */
  bool ok = length >= 7 && length < capacity &&
            wcsncmp(full, L"\\\\?\\", 4) == 0 && full[5] == L':' &&
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full + 4, -1,
                                out, out_size > INT_MAX ? INT_MAX : (int)out_size,
                                NULL, NULL) != 0;
  free(full);
  return ok;
}

bool file_absolute_path(const char *path, char *out, size_t out_size) {
  wchar_t *wide = file_wide_path(path);
  if (!wide || !out_size) {
    free(wide);
    return false;
  }
  DWORD capacity = GetFullPathNameW(wide, 0, NULL, NULL);
  wchar_t *full = capacity && capacity <= 32767
                       ? malloc((size_t)capacity * sizeof(*full))
                       : NULL;
  DWORD length = full ? GetFullPathNameW(wide, capacity, full, NULL) : 0;
  bool ok = length && length < capacity &&
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, out,
                                out_size > INT_MAX ? INT_MAX : (int)out_size,
                                NULL, NULL) != 0;
  free(full);
  free(wide);
  return ok;
}

char *file_read_bounded_sized(const char *path, size_t limit, size_t *length) {
  wchar_t *wide = file_wide_path(path);
  if (!wide)
    return NULL;
  HANDLE file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT,
                            NULL);
  free(wide);
  if (file == INVALID_HANDLE_VALUE)
    return NULL;
  char *data = NULL;
  BY_HANDLE_FILE_INFORMATION info;
  if (GetFileType(file) == FILE_TYPE_DISK &&
      GetFileInformationByHandle(file, &info) &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
    uint64_t size = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
    if (size && size <= limit && size < SIZE_MAX) {
      data = malloc((size_t)size + 1);
      if (data) {
        size_t offset = 0;
        while (offset < size) {
          DWORD count;
          DWORD requested = size - offset > MAXDWORD ? MAXDWORD : (DWORD)(size - offset);
          if (!ReadFile(file, data + offset, requested, &count, NULL) || !count)
            break;
          offset += count;
        }
        if (offset == size) {
          data[offset] = '\0';
          *length = (size_t)size;
        } else {
          free(data);
          data = NULL;
        }
      }
    }
  }
  CloseHandle(file);
  return data;
}

static HANDLE open_private_sibling(const wchar_t *path, wchar_t **temporary) {
  PSECURITY_DESCRIPTOR descriptor;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;FA;;;OW)(A;;FA;;;SY)", SDDL_REVISION_1, &descriptor, NULL))
    return INVALID_HANDLE_VALUE;
  SECURITY_ATTRIBUTES security = {sizeof(security), descriptor, FALSE};
  size_t capacity = wcslen(path) + _countof(L".tmp.0123456789abcdef");
  *temporary = malloc(capacity * sizeof(**temporary));
  HANDLE handle = INVALID_HANDLE_VALUE;
  for (int attempt = 0; *temporary && attempt < 8; ++attempt) {
    uint64_t random;
    if (BCryptGenRandom(NULL, (unsigned char *)&random, sizeof(random),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0 ||
        swprintf(*temporary, capacity, L"%ls.tmp.%016llx", path,
                 (unsigned long long)random) < 0)
      break;
    handle = CreateFileW(*temporary, GENERIC_WRITE, 0, &security, CREATE_NEW,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS)
      break;
  }
  LocalFree(descriptor);
  return handle;
}

bool file_write_replace_stream(const char *path, bool (*writer)(FILE *, void *),
                               void *context) {
  wchar_t *wide = file_wide_path(path);
  if (!wide)
    return false;
  wchar_t *temporary = NULL;
  HANDLE handle = open_private_sibling(wide, &temporary);
  bool ok = false;
  if (handle != INVALID_HANDLE_VALUE) {
    int fd = _open_osfhandle((intptr_t)handle, _O_WRONLY | _O_BINARY);
    FILE *file = fd >= 0 ? _fdopen(fd, "wb") : NULL;
    if (file) {
      ok = writer(file, context) && fflush(file) == 0 && FlushFileBuffers(handle);
      if (fclose(file) != 0)
        ok = false;
    } else if (fd >= 0) {
      _close(fd);
    } else {
      CloseHandle(handle);
    }
    if (ok)
      ok = MoveFileExW(temporary, wide, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok)
      DeleteFileW(temporary);
  }
  free(temporary);
  free(wide);
  return ok;
}

int file_write_new_path(const char *path, bool (*writer)(const char *, void *),
                        void *context) {
  wchar_t *wide = file_wide_path(path);
  if (!wide)
    return -1;
  wchar_t *temporary = NULL;
  HANDLE handle = open_private_sibling(wide, &temporary);
  int result = -1;
  if (handle != INVALID_HANDLE_VALUE) {
    char name[4096];
    if (CloseHandle(handle) &&
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, temporary, -1,
                            name, sizeof(name), NULL, NULL) &&
        writer(name, context)) {
      if (MoveFileExW(temporary, wide, MOVEFILE_WRITE_THROUGH))
        result = 0;
      else if (GetLastError() == ERROR_FILE_EXISTS ||
               GetLastError() == ERROR_ALREADY_EXISTS ||
               GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES)
        result = -2;
    }
    if (result != 0)
      DeleteFileW(temporary);
  }
  free(temporary);
  free(wide);
  return result;
}

static bool create_directory(wchar_t *path) {
  if (CreateDirectoryW(path, NULL))
    return true;
  if (GetLastError() != ERROR_ALREADY_EXISTS)
    return false;
  DWORD attrs = GetFileAttributesW(path);
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

int file_ensure_directory(const char *path) {
  wchar_t *wide = file_wide_path(path);
  if (!wide)
    return -1;
  DWORD capacity = GetFullPathNameW(wide, 0, NULL, NULL);
  wchar_t *full = capacity && capacity <= 32767
                       ? malloc((size_t)capacity * sizeof(*full))
                       : NULL;
  DWORD length = full ? GetFullPathNameW(wide, capacity, full, NULL) : 0;
  free(wide);
  /* The Windows port currently qualifies local drive paths. */
  if (length < 3 || length >= capacity || full[1] != L':' || full[2] != L'\\') {
    free(full);
    return -1;
  }
  bool ok = true;
  for (wchar_t *part = full + 3; ok && *part; ++part) {
    if (*part == L'\\') {
      *part = L'\0';
      ok = create_directory(full);
      *part = L'\\';
    }
  }
  if (ok)
    ok = create_directory(full);
  free(full);
  return ok ? 0 : -1;
}

#endif /* _WIN32 */
