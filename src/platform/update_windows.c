// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

/*
 * Windows update primitives.
 *
 * This file is selected by CMake only on WIN32 and is not exercised by the
 * Linux test suite. It mirrors the POSIX versioned-directory layout:
 *
 *   <root>\versions\<version>\bin\cdm.exe
 *   <root>\current  (directory symbolic link)
 *   <root>\.previous
 *
 * Windows does not allow replacing a directory symlink with rename() the way
 * POSIX does. Activation creates a fresh symlink and moves it over `current`
 * with MoveFileExW(MOVEFILE_REPLACE_EXISTING); if the filesystem rejects that,
 * the adapter removes the old link and retries. The previous version is
 * recorded before the swap so a crash leaves a recoverable install.
 *
 * Unprivileged symlink creation requires Windows 10 1703+ Developer Mode (or
 * SeCreateSymbolicLinkPrivilege). The error message tells the installer how to
 * recover when neither is available.
 */

#ifdef _WIN32

#include "update.h"
#include "file_io.h"
#include "file_io_windows.h"
#include "paths.h"
#include "../update/apply.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <string.h>
#include <windows.h>

#define CDM_UPDATE_LINK_RETRIES 8
#define CDM_SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2

static void set_error(char *error, size_t error_size, const char *message) {
  if (error && error_size)
    snprintf(error, error_size, "%s", message);
}

static void set_error_windows(char *error, size_t error_size,
                              const char *message, DWORD code) {
  if (error && error_size)
    snprintf(error, error_size, "%s (Windows error %lu)", message,
             (unsigned long)code);
}

static bool version_safe(const char *version) {
  if (!version || !version[0] || strlen(version) > 64)
    return false;
  for (const char *p = version; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '+' ||
          c == '_'))
      return false;
  }
  return strcmp(version, ".") != 0 && strcmp(version, "..") != 0;
}

static bool path_exists(const char *path, bool *is_directory) {
  DWORD attributes = GetFileAttributesA(path);
  if (attributes == INVALID_FILE_ATTRIBUTES)
    return false;
  if (is_directory)
    *is_directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  return true;
}

static bool directory_exists(const char *path) {
  bool is_directory = false;
  return path_exists(path, &is_directory) && is_directory;
}

static bool regular_file_exists(const char *path) {
  bool is_directory = false;
  return path_exists(path, &is_directory) && !is_directory;
}

static bool flush_directory(const char *path) {
  HANDLE handle = CreateFileA(path, FILE_LIST_DIRECTORY,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (handle == INVALID_HANDLE_VALUE)
    return false;
  bool ok = FlushFileBuffers(handle) != 0;
  CloseHandle(handle);
  return ok;
}

static bool write_atomic_text(const char *path, const char *text,
                              char *error, size_t error_size) {
  char temporary[1400];
  if (snprintf(temporary, sizeof(temporary), "%s.tmp.%lu", path,
               (unsigned long)GetCurrentProcessId()) >=
      (int)sizeof(temporary)) {
    set_error(error, error_size, "rollback marker path is too long");
    return false;
  }
  HANDLE handle =
      CreateFileA(temporary, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                  FILE_ATTRIBUTE_NORMAL, NULL);
  if (handle == INVALID_HANDLE_VALUE) {
    set_error_windows(error, error_size,
                      "could not create the rollback marker",
                      GetLastError());
    return false;
  }

  bool ok = true;
  size_t length = strlen(text);
  size_t used = 0;
  while (ok && used < length) {
    DWORD chunk = (DWORD)((length - used > 0x7fffffff)
                              ? 0x7fffffff
                              : (length - used));
    DWORD wrote = 0;
    if (!WriteFile(handle, text + used, chunk, &wrote, NULL) || wrote == 0)
      ok = false;
    else
      used += wrote;
  }
  if (ok)
    ok = FlushFileBuffers(handle) != 0;
  if (!CloseHandle(handle))
    ok = false;
  if (ok)
    ok = MoveFileExA(temporary, path,
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
  if (!ok) {
    DeleteFileA(temporary);
    set_error(error, error_size, "could not record the previous version");
  }
  return ok;
}

/** Resolve the version component of the `current` directory symlink. */
static void read_current(const char *root, char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  out[0] = '\0';
  char link_path[1200];
  if (snprintf(link_path, sizeof(link_path), "%s\\current", root) >=
      (int)sizeof(link_path))
    return;

  HANDLE handle = CreateFileA(link_path, 0,
                              FILE_SHARE_READ | FILE_SHARE_WRITE |
                                  FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (handle == INVALID_HANDLE_VALUE)
    return;
  char final_path[1024];
  DWORD length = GetFinalPathNameByHandleA(handle, final_path,
                                           (DWORD)sizeof(final_path),
                                           FILE_NAME_NORMALIZED);
  CloseHandle(handle);
  if (length == 0 || length >= sizeof(final_path))
    return;
  char *base = strrchr(final_path, '\\');
  base = base ? base + 1 : final_path;
  snprintf(out, out_size, "%s", base);
}

static bool create_version_link(const char *link_target, const char *temporary,
                                char *error, size_t error_size) {
  DWORD flags = SYMBOLIC_LINK_FLAG_DIRECTORY |
                CDM_SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
  if (CreateSymbolicLinkA(temporary, link_target, flags))
    return true;
  DWORD code = GetLastError();
  if (code == ERROR_INVALID_PARAMETER) {
    /* Older Windows builds reject the unprivileged flag. */
    if (CreateSymbolicLinkA(temporary, link_target,
                            SYMBOLIC_LINK_FLAG_DIRECTORY))
      return true;
    code = GetLastError();
  }
  if (code == ERROR_PRIVILEGE_NOT_HELD) {
    set_error(error, error_size,
              "creating the version link requires Developer Mode or an "
              "elevated installer");
  } else {
    set_error_windows(error, error_size,
                      "could not create the version link", code);
  }
  return false;
}

bool cdm_platform_update_activate(const char *root, const char *version,
                                  char *previous, size_t previous_size,
                                  char *error, size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (previous && previous_size)
    previous[0] = '\0';
  if (!root || !root[0] || !version_safe(version)) {
    set_error(error, error_size, "invalid install root or version");
    return false;
  }

  char versions[1200];
  char target_dir[1400];
  char target_binary[1600];
  if (snprintf(versions, sizeof(versions), "%s\\versions", root) >=
          (int)sizeof(versions) ||
      snprintf(target_dir, sizeof(target_dir), "%s\\%s", versions, version) >=
          (int)sizeof(target_dir) ||
      snprintf(target_binary, sizeof(target_binary), "%s\\bin\\cdm.exe",
               target_dir) >= (int)sizeof(target_binary)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }
  if (!directory_exists(root) || !directory_exists(versions)) {
    set_error(error, error_size, "the install root has no versions directory");
    return false;
  }
  if (!regular_file_exists(target_binary)) {
    set_error(error, error_size, "the staged version has no bin\\cdm.exe");
    return false;
  }

  char current_path[1200];
  if (snprintf(current_path, sizeof(current_path), "%s\\current", root) >=
      (int)sizeof(current_path)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }
  bool current_is_directory = false;
  if (path_exists(current_path, &current_is_directory) &&
      !current_is_directory) {
    set_error(error, error_size,
              "the install's current entry is not a directory link");
    return false;
  }

  char old_version[80];
  read_current(root, old_version, sizeof(old_version));
  if (previous && previous_size)
    snprintf(previous, previous_size, "%s", old_version);

  char marker[1200];
  if (snprintf(marker, sizeof(marker), "%s\\.previous", root) >=
      (int)sizeof(marker)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }
  if (old_version[0]) {
    if (!write_atomic_text(marker, old_version, error, error_size))
      return false;
  } else {
    DeleteFileA(marker);
  }

  char link_target[1200];
  if (snprintf(link_target, sizeof(link_target), "versions\\%s", version) >=
      (int)sizeof(link_target)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }

  bool swapped = false;
  for (int attempt = 0; attempt < CDM_UPDATE_LINK_RETRIES; attempt++) {
    char temporary[1400];
    if (snprintf(temporary, sizeof(temporary), "%s\\.current.%lu.%d", root,
                 (unsigned long)GetCurrentProcessId(), attempt) >=
        (int)sizeof(temporary)) {
      set_error(error, error_size, "install path is too long");
      return false;
    }
    DeleteFileA(temporary);
    RemoveDirectoryA(temporary);
    if (!create_version_link(link_target, temporary, error, error_size))
      return false;

    if (MoveFileExA(temporary, current_path,
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      swapped = true;
      break;
    }
    DWORD code = GetLastError();
    RemoveDirectoryA(temporary);
    DeleteFileA(temporary);
    if (code != ERROR_ALREADY_EXISTS && code != ERROR_ACCESS_DENIED &&
        code != ERROR_DIR_NOT_EMPTY) {
      set_error_windows(error, error_size,
                        "could not activate the new version", code);
      return false;
    }

    /* Some filesystems refuse to replace a link in one move. Remove it and
     * retry; the versioned directory and .previous marker still make the
     * operation recoverable. */
    RemoveDirectoryA(current_path);
    DeleteFileA(current_path);
    if (!create_version_link(link_target, temporary, error, error_size))
      return false;
    if (MoveFileExA(temporary, current_path,
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      swapped = true;
      break;
    }
    code = GetLastError();
    RemoveDirectoryA(temporary);
    DeleteFileA(temporary);
    if (code != ERROR_ALREADY_EXISTS && code != ERROR_ACCESS_DENIED &&
        code != ERROR_DIR_NOT_EMPTY) {
      set_error_windows(error, error_size,
                        "could not activate the new version", code);
      return false;
    }
  }
  if (!swapped) {
    set_error(error, error_size, "could not activate the new version");
    return false;
  }

  (void)flush_directory(root);
  return true;
}

bool cdm_platform_update_previous(const char *root, char *out,
                                  size_t out_size) {
  if (!out || out_size == 0)
    return false;
  out[0] = '\0';
  if (!root || !root[0])
    return false;
  char marker[1200];
  if (snprintf(marker, sizeof(marker), "%s\\.previous", root) >=
      (int)sizeof(marker))
    return false;
  HANDLE handle = CreateFileA(marker, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (handle == INVALID_HANDLE_VALUE)
    return false;
  char buffer[80];
  DWORD got = 0;
  bool ok = ReadFile(handle, buffer, (DWORD)sizeof(buffer) - 1, &got, NULL) != 0;
  CloseHandle(handle);
  if (!ok)
    return false;
  buffer[got] = '\0';
  while (got > 0 && (buffer[got - 1] == '\n' || buffer[got - 1] == '\r' ||
                     buffer[got - 1] == ' '))
    buffer[--got] = '\0';
  if (!version_safe(buffer))
    return false;
  snprintf(out, out_size, "%s", buffer);
  return true;
}

bool cdm_platform_update_replace_file(const char *target, const char *new_file,
                                      const char *backup, char *error,
                                      size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!target || !new_file || !backup || !target[0] || !new_file[0] ||
      !backup[0]) {
    set_error(error, error_size, "invalid update paths");
    return false;
  }
  if (!regular_file_exists(new_file)) {
    set_error(error, error_size, "the downloaded update is missing");
    return false;
  }

  bool had_target = regular_file_exists(target);
  if (had_target) {
    DeleteFileA(backup);
    if (!MoveFileExA(target, backup,
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      set_error_windows(error, error_size,
                        "could not preserve the current binary",
                        GetLastError());
      return false;
    }
  }

  if (!MoveFileExA(new_file, target,
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DWORD code = GetLastError();
    if (had_target)
      MoveFileExA(backup, target,
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    set_error_windows(error, error_size, "could not replace the binary", code);
    return false;
  }

  char directory[1200];
  snprintf(directory, sizeof(directory), "%s", target);
  char *slash = strrchr(directory, '\\');
  if (slash) {
    *slash = '\0';
    (void)flush_directory(directory);
  }
  return true;
}

bool cdm_platform_update_restore_file(const char *target, const char *backup,
                                      char *error, size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!target || !backup || !target[0] || !backup[0]) {
    set_error(error, error_size, "invalid rollback paths");
    return false;
  }
  if (!regular_file_exists(backup)) {
    set_error(error, error_size, "no previous binary is available");
    return false;
  }
  if (!MoveFileExA(backup, target,
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    set_error_windows(error, error_size,
                      "could not restore the previous binary", GetLastError());
    return false;
  }
  return true;
}

static bool start_process(const wchar_t *application, wchar_t *command,
                          HANDLE *process) {
  STARTUPINFOW start = {.cb = sizeof(start)};
  PROCESS_INFORMATION info;
  if (!CreateProcessW(application, command, NULL, NULL, FALSE,
                      CREATE_NO_WINDOW, NULL, NULL, &start, &info))
    return false;
  CloseHandle(info.hThread);
  if (process)
    *process = info.hProcess;
  else
    CloseHandle(info.hProcess);
  return true;
}

static void remove_runner(const wchar_t *directory) {
  wchar_t path[4096];
  if (swprintf(path, _countof(path), L"%ls\\*", directory) < 0)
    return;
  WIN32_FIND_DATAW entry;
  HANDLE search = FindFirstFileW(path, &entry);
  if (search != INVALID_HANDLE_VALUE) {
    do {
      if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
          swprintf(path, _countof(path), L"%ls\\%ls", directory, entry.cFileName) >= 0)
        DeleteFileW(path);
    } while (FindNextFileW(search, &entry));
    FindClose(search);
  }
  RemoveDirectoryW(directory);
}

static bool copy_runtime(const wchar_t *installed, const wchar_t *directory,
                         const wchar_t *runner) {
  if (!CopyFileW(installed, runner, TRUE))
    return false;
  const wchar_t *slash = wcsrchr(installed, L'\\');
  wchar_t from[4096], to[4096];
  if (!slash || swprintf(from, _countof(from), L"%.*ls\\*.dll",
                        (int)(slash - installed), installed) < 0)
    return false;

  WIN32_FIND_DATAW entry;
  HANDLE search = FindFirstFileW(from, &entry);
  if (search == INVALID_HANDLE_VALUE)
    return GetLastError() == ERROR_FILE_NOT_FOUND;
  bool ok = true;
  do {
    if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
      continue;
    ok = swprintf(from, _countof(from), L"%.*ls\\%ls",
                  (int)(slash - installed), installed, entry.cFileName) >= 0 &&
         swprintf(to, _countof(to), L"%ls\\%ls", directory, entry.cFileName) >= 0 &&
         CopyFileW(from, to, TRUE);
  } while (ok && FindNextFileW(search, &entry));
  ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
  FindClose(search);
  return ok;
}

bool cdm_platform_update_spawn_setup(const char *setup, const char *installed,
                                      unsigned long long size, const char *sha256,
                                      const char *signature, unsigned long wait_pid,
                                      char *error, size_t error_size) {
  char absolute[4096];
  wchar_t *setup_path = file_absolute_path(setup, absolute, sizeof(absolute))
                            ? file_wide_path(absolute) : NULL;
  wchar_t *exe_path = file_wide_path(installed);
  wchar_t *proof = file_wide_path(signature);
  wchar_t *digest = file_wide_path(sha256);
  bool ok = false;
  if (setup_path && exe_path && proof && digest) {
    wchar_t directory[4096], runner[4096], command[12288];
    wchar_t *slash = wcsrchr(setup_path, L'\\');
    wchar_t *other = wcsrchr(setup_path, L'/');
    if (other && (!slash || other > slash))
      slash = other;
    if (slash && swprintf(directory, _countof(directory),
          L"%.*ls\\runner-%lu-%llu", (int)(slash - setup_path), setup_path,
          GetCurrentProcessId(), GetTickCount64()) >= 0 &&
        swprintf(runner, _countof(runner), L"%ls\\cdm-update.exe", directory) >= 0 &&
        CreateDirectoryW(directory, NULL)) {
      if (copy_runtime(exe_path, directory, runner) &&
          swprintf(command, _countof(command),
                   L"\"%ls\" update-helper --setup \"%ls\" \"%ls\" %llu \"%ls:%ls\" %lu",
                   runner, setup_path, exe_path, size, digest, proof, wait_pid) >= 0)
        ok = start_process(runner, command, NULL);
      if (!ok)
        remove_runner(directory);
    }
  }
  free(setup_path);
  free(exe_path);
  free(proof);
  free(digest);
  if (!ok)
    set_error(error, error_size, "could not start the Windows update helper");
  return ok;
}

static bool wait_for_exit(DWORD pid) {
  HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!parent)
    return GetLastError() == ERROR_INVALID_PARAMETER;
  bool exited = WaitForSingleObject(parent, 120000) == WAIT_OBJECT_0;
  CloseHandle(parent);
  return exited;
}

static BOOL CALLBACK close_desktop_window(HWND window, LPARAM argument) {
  const wchar_t *gui = (const wchar_t *)argument;
  DWORD pid = 0;
  if (!GetWindowThreadProcessId(window, &pid))
    return TRUE;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process)
    return TRUE;
  wchar_t path[4096];
  DWORD length = _countof(path);
  bool installed_gui = QueryFullProcessImageNameW(process, 0, path, &length) &&
                       _wcsicmp(path, gui) == 0;
  CloseHandle(process);
  if (installed_gui)
    PostMessageW(window, WM_CLOSE, 0, 0);
  return TRUE;
}

static bool wait_for_desktop(wchar_t *exe) {
  const wchar_t *slash = wcsrchr(exe, L'\\');
  wchar_t gui[4096];
  if (!slash || swprintf(gui, _countof(gui), L"%.*ls\\cdm-gui.exe",
                         (int)(slash - exe), exe) < 0)
    return false;
  EnumWindows(close_desktop_window, (LPARAM)gui);
  for (unsigned i = 0; i < 150; i++) {
    HANDLE file = CreateFileW(gui, GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, 0, NULL);
    if (file != INVALID_HANDLE_VALUE) {
      CloseHandle(file);
      return true;
    }
    if (GetLastError() == ERROR_FILE_NOT_FOUND)
      return true;
    Sleep(100);
  }
  return false;
}

int cdm_platform_update_run_setup(const char *setup, const char *installed,
                                   unsigned long long size, const char *verification,
                                   unsigned long wait_pid) {
  char error[256] = {0};
  char digest[65];
  const char *signature = strlen(verification) > 65 && verification[64] == ':'
                              ? verification + 65 : "";
  snprintf(digest, sizeof(digest), "%.64s", verification);
  wchar_t *setup_path = file_wide_path(setup);
  wchar_t *exe = file_wide_path(installed);
  wchar_t command[8192];
  bool daemon_exited = !wait_pid || wait_for_exit(wait_pid);
  HANDLE guard = setup_path
      ? CreateFileW(setup_path, GENERIC_READ, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL)
      : INVALID_HANDLE_VALUE;
  BY_HANDLE_FILE_INFORMATION info;
  HANDLE process = NULL;
  if (!daemon_exited) {
    set_error(error, sizeof(error), "cdm did not shut down before setup");
  } else if (!exe || !wait_for_desktop(exe)) {
    set_error(error, sizeof(error), "close other cdm windows and retry the update");
  } else if (guard == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(guard, &info) ||
             (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
    set_error(error, sizeof(error), "could not reopen the verified setup file");
  } else if (!signature[0]) {
    set_error(error, sizeof(error), "the setup has no signature");
  } else if (cdm_update_verify_file(setup, size, digest, signature, error, sizeof(error))) {
    if (swprintf(command, _countof(command), L"\"%ls\" /quiet /norestart", setup_path) < 0 ||
        !start_process(setup_path, command, &process))
      set_error_windows(error, sizeof(error), "could not launch setup", GetLastError());
  }
  if (process) {
    DWORD exit_code = ERROR_INSTALL_FAILURE;
    if (WaitForSingleObject(process, INFINITE) == WAIT_OBJECT_0)
      (void)GetExitCodeProcess(process, &exit_code);
    CloseHandle(process);
    if (exit_code != ERROR_SUCCESS)
      set_error_windows(error, sizeof(error), "Windows setup returned an error", exit_code);
  }
  if (guard != INVALID_HANDLE_VALUE)
    CloseHandle(guard);

  char status[1024];
  cdm_path_state_file("update-error", status, sizeof(status));
  if (error[0])
    (void)file_write_replace(status, error, strlen(error));
  else
    (void)file_remove(status);
  if (daemon_exited && exe &&
      swprintf(command, _countof(command), L"\"%ls\" gui", exe) >= 0)
    (void)start_process(exe, command, NULL);
  free(setup_path);
  free(exe);
  return error[0] ? 1 : 0;
}

#endif /* _WIN32 */
