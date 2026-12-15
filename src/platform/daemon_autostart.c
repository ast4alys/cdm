// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "daemon_autostart.h"

#include "../utils/log.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "ipc_socket.h"
#elif defined(__APPLE__)
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include "file_io.h"
#include "ipc_socket.h"
#include "spawn.h"
#else
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include "file_io.h"
#include "ipc_socket.h"
#include "paths.h"
#include "spawn.h"
#endif

#if defined(_WIN32)

/* -------------------------------------------------------------------------
 * Windows: per-user Run key. Uninstall must remove only this value.
 * ---------------------------------------------------------------------- */

#define CDM_RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define CDM_RUN_VALUE L"cdm-daemon"

/* Windows Run entries support command lines up to 260 characters. */
#define CDM_RUN_COMMAND_CAP (MAX_PATH + 1)

static int windows_run_error(LSTATUS status) {
  fprintf(stderr, "Could not access the cdm login entry (Windows error %ld).\n",
          (long)status);
  return -1;
}

static bool windows_run_missing(LSTATUS status) {
  return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

static LSTATUS windows_open_run(REGSAM access, bool create, HKEY *key) {
  HKEY user;
  LSTATUS status = RegOpenCurrentUser(KEY_READ, &user);
  if (status != ERROR_SUCCESS)
    return status;
  HKEY root = user;
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  wchar_t id[33];
  DWORD length = GetEnvironmentVariableW(L"CDM_TEST_AUTOSTART_REGISTRY", id,
                                         _countof(id));
  if (length || GetLastError() != ERROR_ENVVAR_NOT_FOUND) {
    if (length != 32 || wcsspn(id, L"0123456789abcdef") != 32) {
      fprintf(stderr, "Invalid login registry fixture ID.\n");
      RegCloseKey(user);
      return ERROR_INVALID_PARAMETER;
    }
    wchar_t path[96];
    swprintf(path, _countof(path), L"Software\\cdm\\AutostartTests\\%ls", id);
    status = RegOpenKeyExW(user, path, 0, KEY_READ | KEY_WRITE, &root);
    if (status != ERROR_SUCCESS) {
      RegCloseKey(user);
      return status;
    }
  }
#endif
  status = create
      ? RegCreateKeyExW(root, CDM_RUN_KEY, 0, NULL, 0, access, NULL, key, NULL)
      : RegOpenKeyExW(root, CDM_RUN_KEY, 0, access, key);
  if (root != user)
    RegCloseKey(root);
  RegCloseKey(user);
  return status;
}

static DWORD windows_run_command(const wchar_t *executable, wchar_t *command) {
  int length = swprintf(command, CDM_RUN_COMMAND_CAP, L"\"%ls\" daemon", executable);
  return length < 0 || length >= CDM_RUN_COMMAND_CAP
             ? 0 : (DWORD)((length + 1) * sizeof(*command));
}

int daemon_autostart_windows_remove_install(const wchar_t *executable) {
  wchar_t expected[CDM_RUN_COMMAND_CAP], existing[CDM_RUN_COMMAND_CAP];
  DWORD bytes = windows_run_command(executable, expected);
  if (!bytes)
    return 0; /* The login adapter could not have registered this path. */

  HKEY key;
  LSTATUS status = windows_open_run(KEY_QUERY_VALUE | KEY_SET_VALUE, false, &key);
  if (status == ERROR_SUCCESS) {
    DWORD size = sizeof(existing), type;
    status = RegQueryValueExW(key, CDM_RUN_VALUE, NULL, &type, (BYTE *)existing, &size);
    if (status == ERROR_SUCCESS && type == REG_SZ && size == bytes &&
        CompareStringOrdinal(existing, (int)(size / sizeof(*existing)), expected,
                             (int)(bytes / sizeof(*expected)), TRUE) == CSTR_EQUAL)
      status = RegDeleteValueW(key, CDM_RUN_VALUE);
    RegCloseKey(key);
  }
  return status == ERROR_SUCCESS || status == ERROR_MORE_DATA || windows_run_missing(status)
             ? 0 : windows_run_error(status);
}

#ifndef CDM_MSI_CUSTOM_ACTION
static int windows_show_status(void) {
  HKEY key = NULL;
  bool enabled = false;
  LSTATUS status = windows_open_run(KEY_QUERY_VALUE, false, &key);
  if (status == ERROR_SUCCESS) {
    wchar_t value[CDM_RUN_COMMAND_CAP];
    DWORD size = sizeof(value);
    DWORD type = 0;
    status = RegQueryValueExW(key, CDM_RUN_VALUE, NULL, &type, (BYTE *)value, &size);
    RegCloseKey(key);
    enabled = status == ERROR_SUCCESS && type == REG_SZ &&
              size >= 2 * sizeof(*value) && size % sizeof(*value) == 0 &&
              value[0] && value[size / sizeof(*value) - 1] == L'\0';
  }
  if (status != ERROR_SUCCESS && !windows_run_missing(status))
    return windows_run_error(status);
  printf("Autostart: %s\n", enabled ? "enabled" : "disabled");
  printf("Entry: HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run\\"
         "cdm-daemon\n");
  IpcProcessId pid = 0;
  int daemon_state = ipc_server_get_pid(&pid);
  if (daemon_state == 1)
    printf("Daemon: running (pid %lu)\n", (unsigned long)pid);
  else
    printf("Daemon: not running\n");
  return daemon_state < 0 ? -1 : 0;
}

static int windows_set_enabled(bool enabled) {
  wchar_t command[CDM_RUN_COMMAND_CAP];
  DWORD bytes = 0;
  if (enabled) {
    wchar_t exe[CDM_RUN_COMMAND_CAP];
    DWORD length = GetModuleFileNameW(NULL, exe, _countof(exe));
    if (length && length < _countof(exe))
      bytes = windows_run_command(exe, command);
    if (!bytes) {
      fprintf(stderr, "The cdm executable path does not fit in a Windows login entry.\n");
      return -1;
    }
  }

  HKEY key = NULL;
  LSTATUS status = windows_open_run(KEY_SET_VALUE | KEY_QUERY_VALUE, enabled, &key);
  if (status == ERROR_SUCCESS) {
    if (enabled)
      status = RegSetValueExW(key, CDM_RUN_VALUE, 0, REG_SZ, (const BYTE *)command, bytes);
    else
      status = RegDeleteValueW(key, CDM_RUN_VALUE);
    if (status == ERROR_SUCCESS && enabled) {
      wchar_t written[CDM_RUN_COMMAND_CAP];
      DWORD size = sizeof(written), type;
      status = RegQueryValueExW(key, CDM_RUN_VALUE, NULL, &type, (BYTE *)written, &size);
      if (status == ERROR_SUCCESS &&
          (type != REG_SZ || size != bytes || memcmp(command, written, bytes) != 0))
        status = ERROR_INVALID_DATA;
    }
    RegCloseKey(key);
  }
  if (status != ERROR_SUCCESS && (enabled || !windows_run_missing(status)))
    return windows_run_error(status);
  printf("Autostart: %s (HKCU\\Software\\Microsoft\\Windows\\CurrentVersion"
         "\\Run\\cdm-daemon)\n",
         enabled ? "enabled" : "disabled");
  return 0;
}

int daemon_autostart_command(const char *action) {
  if (strcmp(action, "status") == 0)
    return windows_show_status() == 0 ? 0 : 1;
  if (strcmp(action, "enable") == 0)
    return windows_set_enabled(true) == 0 ? 0 : 1;
  if (strcmp(action, "disable") == 0)
    return windows_set_enabled(false) == 0 ? 0 : 1;
  return 1;
}
#endif

#elif defined(__APPLE__)

/* -------------------------------------------------------------------------
 * macOS: per-user LaunchAgent. launchd owns process supervision.
 * ---------------------------------------------------------------------- */

#define LAUNCH_AGENT_LABEL "com.cdm.daemon"
#define LAUNCH_AGENT_FILE "com.cdm.daemon.plist"

static int launch_agent_path(char *out, size_t size) {
  const char *home = getenv("HOME");
  if (!home || home[0] != '/')
    return -1;
  int n = snprintf(out, size, "%s/Library/LaunchAgents/%s", home,
                   LAUNCH_AGENT_FILE);
  return n > 0 && (size_t)n < size ? 0 : -1;
}

static int write_launch_agent(const char *path, const char *content) {
  char directory[PATH_MAX];
  snprintf(directory, sizeof(directory), "%s", path);
  char *slash = strrchr(directory, '/');
  if (!slash)
    return -1;
  *slash = '\0';
  if (file_ensure_directory(directory) != 0)
    return -1;
  char temporary[PATH_MAX];
  int n = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
  if (n < 0 || (size_t)n >= sizeof(temporary))
    return -1;
  int fd = mkstemp(temporary);
  if (fd < 0)
    return -1;
  bool ok = fchmod(fd, 0600) == 0;
  FILE *file = ok ? fdopen(fd, "w") : NULL;
  if (!file)
    close(fd);
  if (file) {
    ok = fputs(content, file) != EOF && fflush(file) == 0 &&
         fsync(fileno(file)) == 0;
    if (fclose(file) != 0)
      ok = false;
  }
  if (ok && rename(temporary, path) != 0)
    ok = false;
  if (!ok)
    unlink(temporary);
  return ok ? 0 : -1;
}

static int launch_agent_status(void) {
  char path[PATH_MAX];
  if (launch_agent_path(path, sizeof(path)) != 0)
    return -1;
  printf("Autostart: %s\n", access(path, F_OK) == 0 ? "enabled" : "disabled");
  printf("Entry: %s\n", access(path, F_OK) == 0 ? path : "(none)");
  pid_t pid = 0;
  int daemon_state = ipc_server_get_pid(&pid);
  if (daemon_state == 1)
    printf("Daemon: running (pid %ld)\n", (long)pid);
  else
    printf("Daemon: not running\n");
  return daemon_state < 0 ? -1 : 0;
}

static int launch_agent_set_enabled(bool enabled) {
  char path[PATH_MAX];
  if (launch_agent_path(path, sizeof(path)) != 0)
    return -1;
  if (!enabled) {
    if (unlink(path) != 0 && errno != ENOENT)
      return -1;
    printf("Autostart: disabled (removed %s)\n", path);
    return 0;
  }
  char executable[PATH_MAX];
  get_self_exe_path(executable, sizeof(executable));
  if (!executable[0])
    return -1;
  char content[PATH_MAX * 3];
  int n = snprintf(
      content, sizeof(content),
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
      "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\">\n"
      "<dict>\n"
      "  <key>Label</key><string>%s</string>\n"
      "  <key>ProgramArguments</key>\n"
      "  <array><string>%s</string><string>daemon</string></array>\n"
      "  <key>EnvironmentVariables</key>\n"
      "  <dict><key>CDM_FOREGROUND</key><string>1</string></dict>\n"
      "  <key>RunAtLoad</key><true/>\n"
      "  <key>KeepAlive</key><false/>\n"
      "</dict>\n"
      "</plist>\n",
      LAUNCH_AGENT_LABEL, executable);
  if (n <= 0 || (size_t)n >= sizeof(content) ||
      write_launch_agent(path, content) != 0)
    return -1;
  printf("Autostart: enabled (wrote %s)\n", path);
  return 0;
}

int daemon_autostart_command(const char *action) {
  if (strcmp(action, "status") == 0)
    return launch_agent_status() == 0 ? 0 : 1;
  if (strcmp(action, "enable") == 0)
    return launch_agent_set_enabled(true) == 0 ? 0 : 1;
  if (strcmp(action, "disable") == 0)
    return launch_agent_set_enabled(false) == 0 ? 0 : 1;
  return 1;
}

#else

#define ENTRY_NAME "cdm-daemon.desktop"
#define MAX_ENTRY_SIZE 65536

static int append(char *out, size_t capacity, size_t *used, const char *data,
                  size_t length) {
  if (length >= capacity - *used)
    return -1;
  memcpy(out + *used, data, length);
  *used += length;
  out[*used] = '\0';
  return 0;
}

static int path_join(char *out, size_t size, const char *base,
                     const char *suffix) {
  int n = snprintf(out, size, "%s/%s", base, suffix);
  return n > 0 && (size_t)n < size ? 0 : -1;
}

static int user_entry_path(char *out, size_t size) {
  const char *config = getenv("XDG_CONFIG_HOME");
  char fallback[PATH_MAX];
  if (!config || config[0] != '/') {
    const char *home = getenv("HOME");
    if (!home || home[0] != '/' ||
        path_join(fallback, sizeof(fallback), home, ".config") != 0)
      return -1;
    config = fallback;
  }
  char autostart[PATH_MAX];
  if (path_join(autostart, sizeof(autostart), config, "autostart") != 0)
    return -1;
  return path_join(out, size, autostart, ENTRY_NAME);
}

static int system_entry_path(char *out, size_t size) {
  const char *dirs = getenv("XDG_CONFIG_DIRS");
  if (!dirs || !*dirs)
    dirs = "/etc/xdg";
  const char *part = dirs;
  while (*part) {
    const char *end = strchr(part, ':');
    size_t length = end ? (size_t)(end - part) : strlen(part);
    if (length > 0 && part[0] == '/' && length < PATH_MAX) {
      char base[PATH_MAX], dir[PATH_MAX], candidate[PATH_MAX];
      memcpy(base, part, length);
      base[length] = '\0';
      if (path_join(dir, sizeof(dir), base, "autostart") == 0 &&
          path_join(candidate, sizeof(candidate), dir, ENTRY_NAME) == 0 &&
          access(candidate, F_OK) == 0) {
        if (snprintf(out, size, "%s", candidate) >= (int)size)
          return -1;
        return 0;
      }
    }
    if (!end)
      break;
    part = end + 1;
  }
  return 1;
}

static int read_entry(const char *path, bool user_file, char **content) {
  *content = NULL;
  struct stat info;
  if (lstat(path, &info) != 0)
    return errno == ENOENT ? 1 : -1;
  if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
      info.st_size > MAX_ENTRY_SIZE ||
      (user_file && info.st_uid != getuid()))
    return -1;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return -1;
  char *buffer = calloc((size_t)info.st_size + 2, 1);
  if (!buffer) {
    close(fd);
    return -1;
  }
  size_t used = 0;
  while (used < (size_t)info.st_size) {
    ssize_t count = read(fd, buffer + used, (size_t)info.st_size - used);
    if (count <= 0) {
      free(buffer);
      close(fd);
      return -1;
    }
    used += (size_t)count;
  }
  close(fd);
  *content = buffer;
  return 0;
}

static bool key_value(const char *content, const char *key, char *value,
                      size_t size) {
  bool section = false, found = false;
  size_t key_len = strlen(key);
  const char *line = content;
  while (*line) {
    const char *end = strchr(line, '\n');
    if (!end)
      end = line + strlen(line);
    size_t len = (size_t)(end - line);
    if (len >= 2 && line[0] == '[')
      section = len == strlen("[Desktop Entry]") &&
                strncmp(line, "[Desktop Entry]", len) == 0;
    else if (section && len > key_len &&
             strncmp(line, key, key_len) == 0 && line[key_len] == '=') {
      size_t n = len - key_len - 1;
      if (n >= size)
        n = size - 1;
      memcpy(value, line + key_len + 1, n);
      value[n] = '\0';
      found = true;
    }
    line = *end ? end + 1 : end;
  }
  return found;
}

static bool executable(const char *value) {
  if (!*value)
    return false;
  if (strchr(value, '/'))
    return access(value, X_OK) == 0;
  const char *path = getenv("PATH");
  if (!path)
    return false;
  char *copy = strdup(path);
  if (!copy)
    return false;
  bool found = false;
  char *save = NULL;
  for (char *dir = strtok_r(copy, ":", &save); dir;
       dir = strtok_r(NULL, ":", &save)) {
    char candidate[PATH_MAX];
    if (path_join(candidate, sizeof(candidate), dir, value) == 0 &&
        access(candidate, X_OK) == 0) {
      found = true;
      break;
    }
  }
  free(copy);
  return found;
}

static bool entry_enabled(const char *content) {
  char hidden[16] = {0}, type[32] = {0};
  char exec[PATH_MAX] = {0}, try_exec[PATH_MAX] = {0};
  if (!key_value(content, "Type", type, sizeof(type)) ||
      strcmp(type, "Application") != 0 ||
      !key_value(content, "Exec", exec, sizeof(exec)) || !exec[0])
    return false;
  if (key_value(content, "Hidden", hidden, sizeof(hidden)) &&
      strcmp(hidden, "true") == 0)
    return false;
  return !key_value(content, "TryExec", try_exec, sizeof(try_exec)) ||
         executable(try_exec);
}

/* 1 when the first system entry is runnable, 0 otherwise, -1 on error. */
static int system_entry_enabled(void) {
  char path[PATH_MAX];
  int found = system_entry_path(path, sizeof(path));
  if (found != 0)
    return found < 0 ? -1 : 0;
  char *content = NULL;
  if (read_entry(path, false, &content) != 0)
    return -1;
  int enabled = entry_enabled(content) ? 1 : 0;
  free(content);
  return enabled;
}

static int ensure_user_dir(const char *entry) {
  char dir[PATH_MAX];
  if (snprintf(dir, sizeof(dir), "%s", entry) >= (int)sizeof(dir))
    return -1;
  char *slash = strrchr(dir, '/');
  if (!slash)
    return -1;
  *slash = '\0';
  struct stat info;
  if (lstat(dir, &info) != 0) {
    if (errno != ENOENT || file_ensure_directory(dir) != 0)
      return -1;
    if (lstat(dir, &info) != 0)
      return -1;
  }
  return S_ISDIR(info.st_mode) && info.st_uid == getuid() ? 0 : -1;
}

static int write_entry(const char *path, const char *content) {
  if (ensure_user_dir(path) != 0)
    return -1;
  char *existing = NULL;
  int state = read_entry(path, true, &existing);
  free(existing);
  if (state < 0)
    return -1;
  char temporary[PATH_MAX];
  if (snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path) >=
      (int)sizeof(temporary))
    return -1;
  int fd = mkstemp(temporary);
  if (fd < 0)
    return -1;
  size_t length = strlen(content), offset = 0;
  int result = 0;
  if (fchmod(fd, 0644) != 0)
    result = -1;
  while (result == 0 && offset < length) {
    ssize_t n = write(fd, content + offset, length - offset);
    if (n <= 0)
      result = -1;
    else
      offset += (size_t)n;
  }
  if (result == 0 && fsync(fd) != 0)
    result = -1;
  if (close(fd) != 0)
    result = -1;
  if (result == 0 && rename(temporary, path) != 0)
    result = -1;
  if (result != 0)
    unlink(temporary);
  return result;
}

static int toggle_hidden(const char *source, bool hidden, char *out,
                         size_t capacity) {
  bool section = false, has_section = false, changed = false;
  bool extras_added = false;
  char type[32] = {0}, name[256] = {0}, command[PATH_MAX] = {0};
  bool need_type = !hidden && !key_value(source, "Type", type, sizeof(type));
  bool need_name = !hidden && !key_value(source, "Name", name, sizeof(name));
  bool need_exec = !hidden && !key_value(source, "Exec", command, sizeof(command));
  char exe[PATH_MAX] = {0};
  if (need_exec) {
    get_self_exe_path(exe, sizeof(exe));
    if (exe[0] != '/')
      return -1;
  }
  size_t used = 0;
  const char *line = source;
  while (*line) {
    const char *end = strchr(line, '\n');
    if (!end)
      end = line + strlen(line);
    size_t len = (size_t)(end - line);
    bool heading = len > 0 && line[0] == '[';
    if (heading && section && !changed) {
      const char *key = hidden ? "Hidden=true\n" : "Hidden=false\n";
      if (append(out, capacity, &used, key, strlen(key)) != 0)
        return -1;
      changed = true;
    }
    if (heading && section && !extras_added) {
      char extra[PATH_MAX + 32];
      int n = 0;
      if (need_type && append(out, capacity, &used, "Type=Application\n", 17) != 0)
        return -1;
      if (need_name && append(out, capacity, &used,
                              "Name=Core Download Manager Daemon\n", 34) != 0)
        return -1;
      if (need_exec) {
        n = snprintf(extra, sizeof(extra), "Exec=%s daemon\n", exe);
        if (n < 0 || (size_t)n >= sizeof(extra) ||
            append(out, capacity, &used, extra, (size_t)n) != 0)
          return -1;
      }
      extras_added = true;
    }
    if (heading) {
      section = len == strlen("[Desktop Entry]") &&
                strncmp(line, "[Desktop Entry]", len) == 0;
      has_section |= section;
    }
    if (section && len >= 7 && strncmp(line, "Hidden=", 7) == 0) {
      if (!changed) {
        const char *key = hidden ? "Hidden=true\n" : "Hidden=false\n";
        if (append(out, capacity, &used, key, strlen(key)) != 0)
          return -1;
        changed = true;
      }
    } else {
      if (append(out, capacity, &used, line, len) != 0 ||
          append(out, capacity, &used, "\n", 1) != 0)
        return -1;
    }
    line = *end ? end + 1 : end;
  }
  if (!has_section)
    return -1;
  if (!changed) {
    const char *key = hidden ? "Hidden=true\n" : "Hidden=false\n";
    if (append(out, capacity, &used, key, strlen(key)) != 0)
      return -1;
  }
  if (!extras_added) {
    if (need_type && append(out, capacity, &used, "Type=Application\n", 17) != 0)
      return -1;
    if (need_name && append(out, capacity, &used,
                            "Name=Core Download Manager Daemon\n", 34) != 0)
      return -1;
    if (need_exec) {
      char extra[PATH_MAX + 32];
      int n = snprintf(extra, sizeof(extra), "Exec=%s daemon\n", exe);
      if (n < 0 || (size_t)n >= sizeof(extra) ||
          append(out, capacity, &used, extra, (size_t)n) != 0)
        return -1;
    }
  }
  return 0;
}

typedef enum {
  AUTOSTART_WROTE,
  AUTOSTART_UPDATED,
  AUTOSTART_REMOVED,
  AUTOSTART_USING_SYSTEM
} AutostartAction;

typedef struct {
  AutostartAction action;
  char path[PATH_MAX];
} AutostartChange;

static int set_enabled(bool enabled, AutostartChange *change) {
  char path[PATH_MAX];
  if (user_entry_path(path, sizeof(path)) != 0)
    return -1;
  snprintf(change->path, sizeof(change->path), "%s", path);
  char *current = NULL;
  int state = read_entry(path, true, &current);
  if (state < 0)
    return -1;
  bool had_entry = state == 0;
  if (state == 0) {
    char marker[16] = {0};
    if (enabled && key_value(current, "X-CDM-Generated", marker,
                             sizeof(marker)) && strcmp(marker, "true") == 0) {
      free(current);
      int system_state = system_entry_enabled();
      if (system_state < 0)
        return -1;
      if (system_state == 1) {
        if (unlink(path) != 0)
          return -1;
        change->action = AUTOSTART_REMOVED;
        return 0;
      }
      current = NULL;
      state = 1;
    }
    if (state == 0) {
      char updated[MAX_ENTRY_SIZE + 128] = {0};
      int result = toggle_hidden(current, !enabled, updated, sizeof(updated));
      free(current);
      if (result != 0 || write_entry(path, updated) != 0)
        return -1;
      change->action = AUTOSTART_UPDATED;
      return 0;
    }
  }
  if (!enabled) {
    if (write_entry(path, "[Desktop Entry]\nType=Application\n"
                          "Name=Core Download Manager Daemon\n"
                          "Hidden=true\nX-CDM-Generated=true\n") != 0)
      return -1;
    change->action = had_entry ? AUTOSTART_UPDATED : AUTOSTART_WROTE;
    return 0;
  }
  int system_state = system_entry_enabled();
  if (system_state < 0)
    return -1;
  if (state == 1 && system_state == 1) {
    if (system_entry_path(change->path, sizeof(change->path)) != 0)
      return -1;
    change->action = AUTOSTART_USING_SYSTEM;
    return 0;
  }
  char exe[PATH_MAX] = {0};
  get_self_exe_path(exe, sizeof(exe));
  if (exe[0] != '/')
    return -1;
  char entry[PATH_MAX * 2];
  int length = snprintf(entry, sizeof(entry),
                        "[Desktop Entry]\nType=Application\n"
                        "Name=Core Download Manager Daemon\n"
                        "Exec=%s daemon\nTryExec=%s\nTerminal=false\n"
                        "NoDisplay=true\nHidden=false\nX-CDM-Generated=true\n",
                        exe, exe);
  if (length <= 0 || (size_t)length >= sizeof(entry) ||
      write_entry(path, entry) != 0)
    return -1;
  change->action = had_entry ? AUTOSTART_UPDATED : AUTOSTART_WROTE;
  return 0;
}

static int show_status(void) {
  char path[PATH_MAX];
  if (user_entry_path(path, sizeof(path)) != 0)
    return -1;
  char *content = NULL;
  int state = read_entry(path, true, &content);
  if (state < 0)
    return -1;
  if (state == 1) {
    int found = system_entry_path(path, sizeof(path));
    if (found < 0)
      return -1;
    if (found == 0 && read_entry(path, false, &content) != 0)
      return -1;
    if (found == 1)
      path[0] = '\0';
  }
  pid_t daemon_pid = 0;
  int daemon_state = ipc_server_get_pid(&daemon_pid);
  if (daemon_state < 0) {
    free(content);
    LOG_DEBUG("Autostart status: could not determine daemon PID");
    fprintf(stderr, "cdm daemon status: could not determine daemon PID\n");
    return -2;
  }
  const char *autostart = "unavailable";
  if (content) {
    autostart = entry_enabled(content) ? "enabled" : "disabled";
  }
  printf("Autostart: %s\n", autostart);
  printf("Entry: %s\n", path[0] ? path : "(none)");
  if (daemon_state == 1)
    printf("Daemon: running (pid %ld)\n", (long)daemon_pid);
  else
    printf("Daemon: not running\n");
  free(content);
  return 0;
}

#define SYSTEMD_UNIT_NAME "cdm-daemon.service"

/* systemd user units belong under $XDG_CONFIG_HOME/systemd/user, not under
 * cdm's own config directory. CDM_CONFIG_HOME is treated as that base for
 * portable/test installs. */
static int systemd_base_dir(char *out, size_t size) {
  char cdm_config[PATH_MAX];
  cdm_path_dir(CDM_PATH_CONFIG, cdm_config, sizeof(cdm_config));
  const char *configured = getenv("CDM_CONFIG_HOME");
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  if (configured && configured[0] == '/')
    snprintf(out, size, "%s", configured);
  else if (xdg && xdg[0] == '/')
    snprintf(out, size, "%s", xdg);
  else if (home && home[0] == '/')
    snprintf(out, size, "%s/.config", home);
  else if (cdm_config[0])
    snprintf(out, size, "%s", cdm_config);
  else
    return -1;
  return 0;
}

static int systemd_unit_path(char *out, size_t size) {
  char base[PATH_MAX];
  if (systemd_base_dir(base, sizeof(base)) != 0)
    return -1;
  char directory[PATH_MAX];
  if (path_join(directory, sizeof(directory), base, "systemd/user") != 0)
    return -1;
  return path_join(out, size, directory, SYSTEMD_UNIT_NAME);
}

static int systemd_wants_path(char *out, size_t size) {
  char base[PATH_MAX];
  if (systemd_base_dir(base, sizeof(base)) != 0)
    return -1;
  char directory[PATH_MAX];
  if (path_join(directory, sizeof(directory), base,
                "systemd/user/default.target.wants") != 0)
    return -1;
  return path_join(out, size, directory, SYSTEMD_UNIT_NAME);
}

/* Explicit opt-in via CDM_AUTOSTART_BACKEND=systemd, or a unit file that a
 * previous session already created. The packaged XDG entry stays the Linux
 * default because it works without a user systemd manager. */
static bool systemd_selected(void) {
  const char *backend = getenv("CDM_AUTOSTART_BACKEND");
  if (backend && strcmp(backend, "xdg") == 0)
    return false;
  if (backend && strcmp(backend, "systemd") == 0)
    return true;
  char unit[PATH_MAX];
  return systemd_unit_path(unit, sizeof(unit)) == 0 &&
         access(unit, F_OK) == 0;
}

static int systemd_set_enabled(bool enabled, AutostartChange *change) {
  char unit[PATH_MAX];
  char wants[PATH_MAX];
  if (systemd_unit_path(unit, sizeof(unit)) != 0 ||
      systemd_wants_path(wants, sizeof(wants)) != 0)
    return -1;
  snprintf(change->path, sizeof(change->path), "%s", enabled ? unit : wants);

  if (!enabled) {
    bool removed = false;
    if (access(wants, F_OK) == 0) {
      if (unlink(wants) != 0)
        return -1;
      removed = true;
    }
    if (access(unit, F_OK) == 0) {
      if (unlink(unit) != 0)
        return -1;
      removed = true;
    }
    change->action = removed ? AUTOSTART_REMOVED : AUTOSTART_UPDATED;
    return 0;
  }

  char exe[PATH_MAX] = {0};
  get_self_exe_path(exe, sizeof(exe));
  if (exe[0] != '/')
    return -1;
  char content[PATH_MAX * 2];
  int length = snprintf(
      content, sizeof(content),
      "[Unit]\n"
      "Description=Core Download Manager daemon\n"
      "After=network-online.target\n"
      "\n"
      "[Service]\n"
      "Type=simple\n"
      "Environment=CDM_FOREGROUND=1\n"
      "ExecStart=%s daemon\n"
      "Restart=on-failure\n"
      "\n"
      "[Install]\n"
      "WantedBy=default.target\n",
      exe);
  if (length <= 0 || (size_t)length >= sizeof(content))
    return -1;
  bool existed = access(unit, F_OK) == 0;
  if (write_entry(unit, content) != 0)
    return -1;

  char wants_directory[PATH_MAX];
  snprintf(wants_directory, sizeof(wants_directory), "%s", wants);
  char *slash = strrchr(wants_directory, '/');
  if (!slash)
    return -1;
  *slash = '\0';
  if (file_ensure_directory(wants_directory) != 0)
    return -1;
  if (symlink(unit, wants) != 0) {
    if (errno != EEXIST || unlink(wants) != 0 || symlink(unit, wants) != 0)
      return -1;
  }
  change->action = existed ? AUTOSTART_UPDATED : AUTOSTART_WROTE;
  return 0;
}

static int systemd_show_status(void) {
  char unit[PATH_MAX];
  char wants[PATH_MAX];
  if (systemd_unit_path(unit, sizeof(unit)) != 0 ||
      systemd_wants_path(wants, sizeof(wants)) != 0)
    return -1;
  bool enabled = access(wants, F_OK) == 0;
  pid_t daemon_pid = 0;
  int daemon_state = ipc_server_get_pid(&daemon_pid);
  if (daemon_state < 0) {
    LOG_DEBUG("Autostart systemd status: could not determine daemon PID");
    fprintf(stderr, "cdm daemon status: could not determine daemon PID\n");
    return -2;
  }
  printf("Autostart: %s\n", enabled ? "enabled" : "disabled");
  printf("Entry: %s\n", access(unit, F_OK) == 0 ? unit : "(none)");
  if (daemon_state == 1)
    printf("Daemon: running (pid %ld)\n", (long)daemon_pid);
  else
    printf("Daemon: not running\n");
  return 0;
}

int daemon_autostart_command(const char *action) {
  int result = -1;
  AutostartChange change = {0};
  if (systemd_selected()) {
    if (strcmp(action, "status") == 0)
      return systemd_show_status() == 0 ? 0 : 1;
    bool enable = strcmp(action, "enable") == 0;
    if (enable || strcmp(action, "disable") == 0) {
      result = systemd_set_enabled(enable, &change);
      if (result == 0) {
        const char *verb = change.action == AUTOSTART_REMOVED ? "removed"
                           : change.action == AUTOSTART_UPDATED ? "updated"
                                                                : "wrote";
        printf("Autostart: %s (%s %s)\n", enable ? "enabled" : "disabled",
               verb, change.path);
        return 0;
      }
      LOG_DEBUG("Autostart systemd update failed for %s at %s", action,
                change.path[0] ? change.path : "(unknown)");
      fprintf(stderr, "cdm daemon %s: could not update systemd unit at %s\n",
              action, change.path[0] ? change.path : "(unknown)");
      return 1;
    }
    return 1;
  }
  if (strcmp(action, "enable") == 0)
    result = set_enabled(true, &change);
  else if (strcmp(action, "disable") == 0)
    result = set_enabled(false, &change);
  else if (strcmp(action, "status") == 0)
    result = show_status();
  if (result == 0 && strcmp(action, "status") != 0) {
    const char *state = strcmp(action, "enable") == 0 ? "enabled" : "disabled";
    if (change.action == AUTOSTART_USING_SYSTEM)
      printf("Autostart: %s (using %s; no file changed)\n", state,
             change.path);
    else {
      const char *verb = change.action == AUTOSTART_REMOVED ? "removed" :
                         change.action == AUTOSTART_UPDATED ? "updated" : "wrote";
      printf("Autostart: %s (%s %s)\n", state, verb, change.path);
    }
  } else if (result == -1) {
    if (change.path[0]) {
      LOG_DEBUG("Autostart update failed for %s at %s", action, change.path);
      fprintf(stderr, "cdm daemon %s: could not update autostart at %s\n",
              action, change.path);
    } else {
      LOG_DEBUG("Autostart inspect failed for %s", action);
      fprintf(stderr, "cdm daemon %s: could not inspect autostart\n", action);
    }
  }
  return result == 0 ? 0 : 1;
}

#endif /* !_WIN32 && !__APPLE__ */
