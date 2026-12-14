// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "spawn.h"

#include "../utils/log.h"

#include <stdio.h>
#include <string.h>

static int split_command(char *text, char *argv[32]) {
  char *read = text;
  char *write = text;
  int count = 0;
  while (*read) {
    while (*read == ' ' || *read == '\t')
      read++;
    if (!*read)
      break;
    if (count >= 31)
      return -1;
    argv[count++] = write;
    char quote = 0;
    while (*read) {
      if (*read == '\\' && read[1]) {
        read++;
        *write++ = *read++;
      } else if (quote && *read == quote) {
        quote = 0;
        read++;
      } else if (!quote && (*read == '\'' || *read == '"')) {
        quote = *read++;
      } else if (!quote && (*read == ' ' || *read == '\t')) {
        read++;
        break;
      } else {
        *write++ = *read++;
      }
    }
    if (quote)
      return -1;
    *write++ = '\0';
  }
  argv[count] = NULL;
  return count;
}

static int split_scanner_args(char *text, char *argv[32]) {
  char *parts[32] = {0};
  int count = split_command(text, parts);
  if (count < 0 || count > 29)
    return -1;
  for (int i = 0; i < count; i++)
    argv[i + 1] = parts[i];
  return count;
}

#ifdef _WIN32

#include "file_io.h"
#include "file_io_windows.h"
#include <limits.h>
#include <stdlib.h>
#include <wchar.h>
#include <windows.h>

void get_self_exe_path(char *buf, size_t buf_size) {
  if (!buf || !buf_size)
    return;
  buf[0] = '\0';
  DWORD capacity = buf_size > 32768 ? 32768 : (DWORD)buf_size;
  wchar_t *path = malloc((size_t)capacity * sizeof(*path));
  if (!path)
    return;
  DWORD length = GetModuleFileNameW(NULL, path, capacity);
  int utf8_capacity = buf_size > INT_MAX ? INT_MAX : (int)buf_size;
  if (length && length < capacity &&
      !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1, buf,
                           utf8_capacity, NULL, NULL))
    buf[0] = '\0';
  free(path);
}

static bool executable_path(const wchar_t *candidate, char *out, size_t size) {
  char utf8[4096];
  DWORD type;
  return GetBinaryTypeW(candidate, &type) &&
         WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, candidate, -1,
                             utf8, sizeof(utf8), NULL, NULL) &&
         file_resolve_existing(utf8, out, size);
}

bool spawn_find_in_path(const char *name, char *buf, size_t buf_size) {
  if (!buf || !buf_size)
    return false;
  buf[0] = '\0';
  wchar_t *wide = file_wide_path(name);
  if (!wide)
    return false;
  bool found = false;
  const wchar_t *slash = wcsrchr(wide, L'/');
  const wchar_t *backslash = wcsrchr(wide, L'\\');
  if (backslash && (!slash || backslash > slash))
    slash = backslash;
  const wchar_t *suffix = wcschr(slash ? slash + 1 : wide, L'.') ? L"" : L".exe";
  wchar_t candidate[4096];
  if (slash || wcschr(wide, L':')) {
    if (swprintf(candidate, _countof(candidate), L"%ls%ls", wide, suffix) >= 0)
      found = executable_path(candidate, buf, buf_size);
  } else {
    DWORD capacity = GetEnvironmentVariableW(L"PATH", NULL, 0);
    wchar_t *path = capacity && capacity <= 32768
                        ? malloc(capacity * sizeof(*path)) : NULL;
    DWORD length = path ? GetEnvironmentVariableW(L"PATH", path, capacity) : 0;
    if (length && length < capacity) {
      wchar_t *context = NULL;
      for (wchar_t *part = wcstok_s(path, L";", &context); part && !found;
           part = wcstok_s(NULL, L";", &context)) {
        size_t count = wcslen(part);
        if (count >= 2 && *part == L'"' && part[count - 1] == L'"') {
          part++;
          count -= 2;
        }
        /* Skip relative entries and the implicit current-directory search. */
        if (count < 3 || part[1] != L':' ||
            (part[2] != L'\\' && part[2] != L'/'))
          continue;
        if (swprintf(candidate, _countof(candidate), L"%.*ls\\%ls%ls",
                     (int)count, part, wide, suffix) >= 0)
          found = executable_path(candidate, buf, buf_size);
      }
    }
    free(path);
  }
  free(wide);
  return found;
}

int spawn_query_ipc_protocol(const char *path, int timeout_ms) {
  (void)path;
  (void)timeout_ms;
  return -1;
}

int spawn_daemon_detached(const char *exe_path) {
  if (!exe_path || !*exe_path)
    return -1;
  int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, exe_path, -1,
                                   NULL, 0);
  if (!length)
    return -1;
  size_t command_size = (size_t)length + _countof(L"\"\" daemon") - 1;
  if (command_size > 32767)
    return -1;
  wchar_t *exe = malloc((size_t)length * sizeof(*exe));
  wchar_t *command = malloc(command_size * sizeof(*command));
  if (!exe || !command ||
      !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, exe_path, -1,
                          exe, length) ||
      swprintf(command, command_size, L"\"%ls\" daemon", exe) < 0) {
    free(command);
    free(exe);
    return -1;
  }

  STARTUPINFOW startup = {.cb = sizeof(startup)};
  PROCESS_INFORMATION pi;
  BOOL ok = CreateProcessW(exe, command, NULL, NULL, FALSE,
                           DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, NULL,
                           NULL, &startup, &pi);
  DWORD error = GetLastError();
  free(command);
  free(exe);
  if (!ok) {
    fprintf(stderr, "CreateProcessW failed: %lu\n", error);
    return -1;
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return 0;
}

int spawn_browser_popup_detached(const char *gui_path, unsigned int offer_id) {
  STARTUPINFOA si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  memset(&pi, 0, sizeof(pi));
  char cmdline[1200];
  snprintf(cmdline, sizeof(cmdline), "\"%s\" --offer %u", gui_path, offer_id);
  BOOL ok = CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                           DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                           NULL, NULL, &si, &pi);
  if (!ok) return -1;
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return 0;
}

void spawn_media_tools_init(void) {}
bool spawn_ffmpeg_available(void) { return false; }
int spawn_ffmpeg_remux(const char *input, const char *output,
                       const _Atomic bool *cancel, const _Atomic bool *pause,
                       int timeout_sec) {
  (void)input; (void)output; (void)cancel; (void)pause; (void)timeout_sec;
  /* TODO(platform): implement argv-safe ffmpeg spawning and cancellation. */
  return -1;
}

int spawn_ffmpeg_merge(const char *video, const char *audio, const char *output,
                       const _Atomic bool *cancel, const _Atomic bool *pause, int timeout_sec) {
 (void)video;(void)audio;(void)output;(void)cancel;(void)pause;(void)timeout_sec;return -1;
}
int spawn_ffmpeg_merge_opus(const char *video, const char *audio, const char *output,
                           const _Atomic bool *cancel, const _Atomic bool *pause, int timeout_sec) {
 (void)video;(void)audio;(void)output;(void)cancel;(void)pause;(void)timeout_sec;return -1;
}

static wchar_t *quote_scanner_arg(wchar_t *out, const wchar_t *arg) {
  *out++ = L'"';
  for (;;) {
    size_t slashes = 0;
    while (*arg == L'\\') {
      ++slashes;
      ++arg;
    }
    if (*arg == L'"' || !*arg)
      slashes = slashes * 2 + (*arg == L'"');
    for (size_t i = 0; i < slashes; ++i)
      *out++ = L'\\';
    if (!*arg)
      break;
    *out++ = *arg++;
  }
  *out++ = L'"';
  return out;
}

static wchar_t *scanner_command_line(char *const argv[], int count) {
  wchar_t *line = malloc(32767 * sizeof(*line));
  if (!line)
    return NULL;
  wchar_t *cursor = line;
  for (int i = 0; i < count; ++i) {
    wchar_t *value = argv[i][0] ? file_wide_path(argv[i]) : NULL;
    size_t length = value ? wcslen(value) : 0;
    if ((argv[i][0] && !value) ||
        2 * length + 4 > 32767 - (size_t)(cursor - line)) {
      free(value);
      free(line);
      return NULL;
    }
    if (i)
      *cursor++ = L' ';
    cursor = quote_scanner_arg(cursor, value ? value : L"");
    free(value);
  }
  *cursor = L'\0';
  return line;
}

static bool scanner_interrupted(const _Atomic bool *cancel, const _Atomic bool *pause) {
  return (cancel && atomic_load(cancel)) || (pause && atomic_load(pause));
}

static bool start_scanner(const wchar_t *exe, wchar_t *line,
                          PROCESS_INFORMATION *process) {
  SECURITY_ATTRIBUTES inheritable = {sizeof(inheritable), NULL, TRUE};
  HANDLE null_io = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (null_io == INVALID_HANDLE_VALUE)
    return false;
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(NULL, 1, 0, &size);
  LPPROC_THREAD_ATTRIBUTE_LIST attributes = size ? malloc(size) : NULL;
  bool initialized = attributes &&
                     InitializeProcThreadAttributeList(attributes, 1, 0, &size);
  bool started = false;
  if (initialized && UpdateProcThreadAttribute(attributes, 0,
          PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &null_io, sizeof(null_io), NULL, NULL)) {
    STARTUPINFOEXW startup = {
        .StartupInfo = {.cb = sizeof(startup), .dwFlags = STARTF_USESTDHANDLES,
                        .hStdInput = null_io, .hStdOutput = null_io, .hStdError = null_io},
        .lpAttributeList = attributes,
    };
    started = CreateProcessW(exe, line, NULL, NULL, TRUE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
        NULL, NULL, &startup.StartupInfo, process) != 0;
  }
  if (initialized)
    DeleteProcThreadAttributeList(attributes);
  free(attributes);
  CloseHandle(null_io);
  return started;
}

static bool stop_scanner_job(HANDLE job) {
  if (!TerminateJobObject(job, 1))
    return false;
  ULONGLONG start = GetTickCount64();
  do {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION counts;
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                   &counts, sizeof(counts), NULL))
      return false;
    if (counts.ActiveProcesses == 0)
      return true;
    Sleep(20);
  } while (GetTickCount64() - start < 2000);
  return false;
}

static int wait_for_scanner(HANDLE process, const _Atomic bool *cancel,
                            const _Atomic bool *pause, int timeout_sec) {
  ULONGLONG limit = (ULONGLONG)timeout_sec * 1000;
  ULONGLONG start = GetTickCount64();
  for (;;) {
    if (scanner_interrupted(cancel, pause))
      return -2;
    ULONGLONG elapsed = GetTickCount64() - start;
    if (elapsed >= limit)
      return 124;
    DWORD remaining = limit - elapsed > 25 ? 25 : (DWORD)(limit - elapsed);
    DWORD wait = WaitForSingleObject(process, remaining);
    if (wait == WAIT_OBJECT_0) {
      DWORD code;
      if (!GetExitCodeProcess(process, &code))
        return -1;
      return code <= INT_MAX ? (int)code : 1;
    }
    if (wait != WAIT_TIMEOUT)
      return -1;
  }
}

int spawn_scanner(const char *command, const char *scanner_args,
                  const char *file_path, const _Atomic bool *cancel,
                  const _Atomic bool *pause, int timeout_sec) {
  if (!command || !*command || !scanner_args || !file_path || !*file_path ||
      timeout_sec < 1 || strlen(scanner_args) >= 2048)
    return -1;
  if (scanner_interrupted(cancel, pause))
    return -2;
  char executable[4096], args[2048];
  if (!spawn_find_in_path(command, executable, sizeof(executable)))
    return -1;
  memcpy(args, scanner_args, strlen(scanner_args) + 1);
  char *argv[32] = {executable};
  int count = split_scanner_args(args, argv);
  if (count < 0)
    return -1;
  argv[count + 1] = (char *)file_path;
  wchar_t *exe = file_wide_path(executable);
  wchar_t *line = scanner_command_line(argv, count + 2);
  HANDLE job = CreateJobObjectW(NULL, NULL);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  PROCESS_INFORMATION process;
  int result = -1;
  if (exe && line && job &&
      SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                              sizeof(limits)) &&
      start_scanner(exe, line, &process)) {
    if (AssignProcessToJobObject(job, process.hProcess)) {
      if (ResumeThread(process.hThread) != (DWORD)-1)
        result = wait_for_scanner(process.hProcess, cancel, pause, timeout_sec);
      if (!stop_scanner_job(job) && result == 0)
        result = -1;
    } else {
      /* The unassigned process has never executed user code. */
      TerminateProcess(process.hProcess, 1);
      WaitForSingleObject(process.hProcess, 2000);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
  }
  if (job)
    CloseHandle(job);
  free(line);
  free(exe);
  return result;
}

int spawn_post_action(const char *action, const char *argument) {
  (void)action;
  (void)argument;
  /* TODO(platform): use a safely quoted CreateProcess argv on Windows. */
  return -1;
}

#else /* Linux / macOS */

#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
void get_self_exe_path(char *buf, size_t buf_size) {
  uint32_t size = (uint32_t)buf_size;
  if (_NSGetExecutablePath(buf, &size) != 0)
    buf[0] = '\0';
}
#else
void get_self_exe_path(char *buf, size_t buf_size) {
  ssize_t len = readlink("/proc/self/exe", buf, buf_size - 1);
  if (len == -1)
    buf[0] = '\0';
  else
    buf[len] = '\0';
}
#endif

static bool executable_file(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

bool spawn_find_in_path(const char *name, char *buf, size_t buf_size) {
  if (!name || !*name || !buf || buf_size == 0)
    return false;

  if (strchr(name, '/')) {
    size_t length = strlen(name);
    if (length >= buf_size || !executable_file(name))
      return false;
    memcpy(buf, name, length + 1);
    return true;
  }

  const char *path = getenv("PATH");
  if (!path)
    return false;
  for (const char *start = path;;) {
    const char *end = strchr(start, ':');
    size_t length = end ? (size_t)(end - start) : strlen(start);
    if (length > 0) {
      char candidate[1024];
      int written = snprintf(candidate, sizeof(candidate), "%.*s/%s",
                             (int)length, start, name);
      if (written > 0 && (size_t)written < sizeof(candidate) &&
          executable_file(candidate)) {
        if ((size_t)written >= buf_size)
          return false;
        memcpy(buf, candidate, (size_t)written + 1);
        return true;
      }
    }
    if (!end)
      break;
    start = end + 1;
  }
  return false;
}

int spawn_query_ipc_protocol(const char *path, int timeout_ms) {
  if (!path || !*path)
    return -1;
  if (timeout_ms <= 0)
    timeout_ms = 1500;

  int output_pipe[2];
  if (pipe(output_pipe) != 0)
    return -1;

  pid_t pid = fork();
  if (pid < 0) {
    close(output_pipe[0]);
    close(output_pipe[1]);
    return -1;
  }
  if (pid == 0) {
    close(output_pipe[0]);
    if (dup2(output_pipe[1], STDOUT_FILENO) < 0)
      _exit(127);
    close(output_pipe[1]);
    int null_fd = open("/dev/null", O_WRONLY);
    if (null_fd >= 0) {
      (void)dup2(null_fd, STDERR_FILENO);
      close(null_fd);
    }
    /* A pre-flag GUI ignores unknown arguments and tries to open a window.
     * Removing the display lets it fail immediately instead of flashing. */
    unsetenv("DISPLAY");
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("WAYLAND_SOCKET");
    execl(path, path, "--ipc-version", (char *)NULL);
    _exit(127);
  }

  close(output_pipe[1]);
  char output[32] = {0};
  ssize_t used = 0;
  struct pollfd descriptor = {.fd = output_pipe[0], .events = POLLIN};
  int ready;
  do {
    ready = poll(&descriptor, 1, timeout_ms);
  } while (ready < 0 && errno == EINTR);
  if (ready > 0 && (descriptor.revents & POLLIN))
    used = read(output_pipe[0], output, sizeof(output) - 1);
  close(output_pipe[0]);

  if (ready <= 0)
    (void)kill(pid, SIGKILL);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (ready <= 0 || used <= 0)
    return -1;

  output[used] = '\0';
  char *end = NULL;
  long value = strtol(output, &end, 10);
  if (end == output || value <= 0 || value > 65535)
    return -1;
  return (int)value;
}

int spawn_post_action(const char *action, const char *argument) {
  if (!action)
    return -1;
#ifdef __APPLE__
  /* TODO(platform): map power actions to the macOS power manager. */
  if (strcmp(action, "shutdown") == 0 || strcmp(action, "sleep") == 0)
    return -1;
#endif
  char command[512];
  char *argv[32] = {0};
  if (strcmp(action, "shutdown") == 0) {
    argv[0] = "systemctl";
    argv[1] = "poweroff";
  } else if (strcmp(action, "sleep") == 0) {
    argv[0] = "systemctl";
    argv[1] = "suspend";
  } else if (strcmp(action, "command") == 0 && argument &&
             strlen(argument) < sizeof(command)) {
    memcpy(command, argument, strlen(argument) + 1);
    if (split_command(command, argv) <= 0)
      return -1;
  } else {
    return -1;
  }
  int error_pipe[2];
  if (pipe(error_pipe) != 0)
    return -1;
  if (fcntl(error_pipe[1], F_SETFD, FD_CLOEXEC) == -1) {
    close(error_pipe[0]);
    close(error_pipe[1]);
    return -1;
  }
  pid_t pid = fork();
  if (pid < 0) {
    close(error_pipe[0]);
    close(error_pipe[1]);
    return -1;
  }
  if (pid == 0) {
    close(error_pipe[0]);
    if (setsid() < 0)
      _exit(127);
    pid_t child = fork();
    if (child < 0)
      _exit(127);
    if (child == 0) {
      int devnull = open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO)
          close(devnull);
      }
      execvp(argv[0], argv);
      char marker = 'E';
      (void)write(error_pipe[1], &marker, 1);
      _exit(127);
    }
    _exit(0);
  }
  close(error_pipe[1]);
  int status = 0;
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    close(error_pipe[0]);
    return -1;
  }
  char marker = 0;
  ssize_t result;
  do {
    result = read(error_pipe[0], &marker, 1);
  } while (result < 0 && errno == EINTR);
  close(error_pipe[0]);
  return result == 0 ? 0 : -1;
}

int spawn_daemon_detached(const char *exe_path) {
  pid_t pid = fork();
  if (pid < 0) {
    LOG_ERROR("first fork failed for '%s'", exe_path);
    return -1;
  }

  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 == 0) {
      execl(exe_path, exe_path, "daemon", (char *)NULL);
      LOG_ERROR("execl failed for '%s'", exe_path);
      _exit(127);
    }
    _exit(0);
  }
  waitpid(pid, NULL, 0);
  LOG_INFO("launched '%s' as daemon", exe_path);
  return 0;
}

int spawn_browser_popup_detached(const char *gui_path, unsigned int offer_id) {
  int ready_pipe[2];
  if (pipe(ready_pipe) != 0)
    return -1;
  pid_t pid = fork();
  if (pid < 0) {
    close(ready_pipe[0]);
    close(ready_pipe[1]);
    return -1;
  }
  if (pid == 0) {
    close(ready_pipe[0]);
    if (setsid() < 0)
      _exit(127);
    pid_t child = fork();
    if (child < 0)
      _exit(127);
    if (child == 0) {
      char ready_fd[16];
      snprintf(ready_fd, sizeof(ready_fd), "%d", ready_pipe[1]);
      setenv("CDM_BROWSER_READY_FD", ready_fd, 1);
      int devnull = open("/dev/null", O_RDWR);
      if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO)
          close(devnull);
      }
      char id[16];
      snprintf(id, sizeof(id), "%u", offer_id);
      execl(gui_path, gui_path, "--offer", id, (char *)NULL);
      _exit(127);
    }
    close(ready_pipe[1]);
    _exit(0);
  }
  close(ready_pipe[1]);
  int status = 0;
  if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
      WEXITSTATUS(status) != 0) {
    close(ready_pipe[0]);
    return -1;
  }
  struct pollfd pollfd = {.fd = ready_pipe[0], .events = POLLIN};
  int ready;
  do {
    ready = poll(&pollfd, 1, 5000);
  } while (ready < 0 && errno == EINTR);
  char marker = 0;
  if (ready > 0 && (pollfd.revents & POLLIN))
    ready = (int)read(ready_pipe[0], &marker, 1);
  close(ready_pipe[0]);
  return ready == 1 && marker == 'R' ? 0 : -1;
}

/* Presence is immutable after call_once; no mutable path lookup during jobs. */
#include <spawn.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <threads.h>
#include <limits.h>
#include <stdint.h>
#include "thread.h"
extern char **environ;
static once_flag ffmpeg_once = ONCE_FLAG_INIT;
static char ffmpeg_executable[1024];

static void locate_ffmpeg(void) {
  const char *path = getenv("PATH");
  if (!path) return;
  for (const char *start = path;;) {
    const char *end = strchr(start, ':');
    size_t length = end ? (size_t)(end - start) : strlen(start);
    char candidate[1024], resolved[PATH_MAX];
    int n = -1;
    if (length < sizeof(candidate))
      n = length ? snprintf(candidate, sizeof(candidate), "%.*s/ffmpeg", (int)length, start)
                 : snprintf(candidate, sizeof(candidate), "./ffmpeg");
    struct stat st;
    if (length < sizeof(candidate) && n >= 0 && (size_t)n < sizeof(candidate) &&
        realpath(candidate, resolved) && strlen(resolved) < sizeof(ffmpeg_executable) &&
        stat(resolved, &st) == 0 && S_ISREG(st.st_mode) && access(resolved, X_OK) == 0) {
      strcpy(ffmpeg_executable, resolved); return;
    }
    if (!end) break;
    start = end + 1;
  }
}

void spawn_media_tools_init(void) { call_once(&ffmpeg_once, locate_ffmpeg); }
bool spawn_ffmpeg_available(void) {
  spawn_media_tools_init(); return ffmpeg_executable[0] != '\0';
}

static bool remux_interrupted(const _Atomic bool *cancel, const _Atomic bool *pause) {
  return (cancel && atomic_load(cancel)) || (pause && atomic_load(pause));
}

static uint64_t monotonic_ms(void) {
  struct timespec time;
  if (clock_gettime(CLOCK_MONOTONIC, &time) != 0) return 0;
  return (uint64_t)time.tv_sec * 1000 + (uint64_t)time.tv_nsec / 1000000;
}

int spawn_scanner(const char *command, const char *scanner_args,
                  const char *file_path, const _Atomic bool *cancel,
                  const _Atomic bool *pause, int timeout_sec) {
  if (!command || !*command || !scanner_args || !file_path || !*file_path ||
      timeout_sec < 1)
    return -1;
  if (remux_interrupted(cancel, pause))
    return -2;
  if (strlen(scanner_args) >= 2048)
    return -1;
  char args[2048];
  memcpy(args, scanner_args, strlen(scanner_args) + 1);
  char *argv[32] = {(char *)command};
  int count = split_scanner_args(args, argv);
  if (count < 0)
    return -1;
  argv[count + 1] = (char *)file_path;
  argv[count + 2] = NULL;

  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0)
    return -1;
  int error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO,
                                                "/dev/null", O_RDONLY, 0);
  if (!error) error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO,
                                                        "/dev/null", O_WRONLY, 0);
  if (!error) error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO,
                                                        "/dev/null", O_WRONLY, 0);
  pid_t pid = -1;
  if (!error) error = posix_spawnp(&pid, command, &actions, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  if (error)
    return -1;
  uint64_t start = monotonic_ms();
  int status = 0;
  for (;;) {
    pid_t got = waitpid(pid, &status, WNOHANG);
    if (got == pid)
      return WIFEXITED(status) ? WEXITSTATUS(status) :
             WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
    if (got < 0 && errno == EINTR)
      continue;
    if (got < 0)
      return -1;
    bool interrupted = remux_interrupted(cancel, pause);
    uint64_t now = monotonic_ms();
    if (interrupted || !start || !now || now - start >= (uint64_t)timeout_sec * 1000) {
      int result = interrupted ? -2 : 124;
      kill(pid, SIGTERM);
      for (int i = 0; i < 5; i++) {
        dm_thread_sleep_ms(100);
        got = waitpid(pid, &status, WNOHANG);
        if (got == pid)
          return result;
      }
      kill(pid, SIGKILL);
      do { got = waitpid(pid, &status, 0); } while (got < 0 && errno == EINTR);
      return result;
    }
    dm_thread_sleep_ms(100);
  }
}

static int run_ffmpeg(const char *input, const char *audio, const char *output,
                       const _Atomic bool *cancel, const _Atomic bool *pause,
                       int timeout_sec, bool transcode_audio) {
  if (!input || !output || timeout_sec < 1 || !spawn_ffmpeg_available()) return -1;
  if (remux_interrupted(cancel, pause)) return -2;
  char *argv[] = {ffmpeg_executable, "-nostdin", "-hide_banner", "-v", "error", "-y",
      "-protocol_whitelist", "file,pipe", "-format_whitelist", "mpegts,mov,aac,mp3",
      "-i", (char *)input, "-c", "copy", "-bsf:a", "aac_adtstoasc", "-f", "mp4",
      (char *)output, NULL};
  char *merge_argv[] = {ffmpeg_executable, "-nostdin", "-hide_banner", "-v", "error", "-y",
      "-protocol_whitelist", "file,pipe", "-format_whitelist", "mpegts,mov,aac,mp3",
      "-i", (char *)input, "-protocol_whitelist", "file,pipe", "-format_whitelist", "mpegts,mov,aac,mp3,matroska,webm,opus",
      "-i", (char *)audio, "-map", "0:v:0", "-map", "1:a:0", "-c", "copy", "-f", "mp4", (char *)output, NULL};
  char *opus_argv[] = {ffmpeg_executable, "-nostdin", "-hide_banner", "-v", "error", "-y",
      "-protocol_whitelist", "file,pipe", "-format_whitelist", "mpegts,mov,aac,mp3",
      "-i", (char *)input, "-protocol_whitelist", "file,pipe", "-format_whitelist", "matroska,webm,opus",
      "-i", (char *)audio, "-map", "0:v:0", "-map", "1:a:0",
      "-c:v", "copy", "-c:a", "aac", "-b:a", "160k", "-f", "mp4",
      (char *)output, NULL};
  char **chosen_argv = audio ? (transcode_audio ? opus_argv : merge_argv) : argv;
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) return -1;
  int error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  if (!error) error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  if (!error) error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  pid_t pid = -1;
  if (!error) error = posix_spawn(&pid, ffmpeg_executable, &actions, NULL, chosen_argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  if (error) return -1;
  uint64_t start = monotonic_ms();
  int status = 0, result = 0;
  for (;;) {
    pid_t got = waitpid(pid, &status, WNOHANG);
    if (got == pid) break;
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) { result = -1; break; }
    bool interrupted = remux_interrupted(cancel, pause);
    if (interrupted || !start || monotonic_ms() - start >= (uint64_t)timeout_sec * 1000) {
      result = interrupted ? -2 : 124;
      kill(pid, SIGTERM);
      for (int i = 0; i < 5; i++) {
        dm_thread_sleep_ms(100);
        got = waitpid(pid, &status, WNOHANG);
        if (got == pid) return result;
      }
      kill(pid, SIGKILL);
      do { got = waitpid(pid, &status, 0); } while (got < 0 && errno == EINTR);
      return result;
    }
    dm_thread_sleep_ms(100);
  }
  if (result) return result;
  return WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
}

int spawn_ffmpeg_remux(const char *input, const char *output,
                       const _Atomic bool *cancel, const _Atomic bool *pause, int timeout_sec) {
  return run_ffmpeg(input, NULL, output, cancel, pause, timeout_sec, false);
}
int spawn_ffmpeg_merge(const char *video, const char *audio, const char *output,
                       const _Atomic bool *cancel, const _Atomic bool *pause, int timeout_sec) {
  if (!audio || !*audio) return -1;
  return run_ffmpeg(video, audio, output, cancel, pause, timeout_sec, false);
}
int spawn_ffmpeg_merge_opus(const char *video, const char *audio, const char *output,
                            const _Atomic bool *cancel, const _Atomic bool *pause, int timeout_sec) {
  if (!audio || !*audio) return -1;
  return run_ffmpeg(video, audio, output, cancel, pause, timeout_sec, true);
}

#endif
