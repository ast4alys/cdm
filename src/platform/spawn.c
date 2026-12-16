// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "spawn.h"

#include "../utils/log.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static char ffmpeg_executable[4096];

static bool process_interrupted(const _Atomic bool *cancel,
                                const _Atomic bool *pause) {
  return (cancel && atomic_load(cancel)) || (pause && atomic_load(pause));
}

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

#include "ffmpeg_setup_windows.h"
#include "file_io.h"
#include "file_io_windows.h"
#include <limits.h>
#include <stdlib.h>
#include <wchar.h>
#include <windows.h>
#include <powrprof.h>
#include <shellapi.h>

static bool ffmpeg_configured;
static char prepared_ffmpeg[sizeof(ffmpeg_executable)];
static _Atomic bool prepared_ffmpeg_ready;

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

static bool find_winget_ffmpeg(void) {
  static const wchar_t suffix[] = L"\\Microsoft\\WinGet\\Links\\ffmpeg.exe";
  wchar_t path[4096];
  DWORD capacity = _countof(path) - _countof(suffix) + 1;
  DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", path, capacity);
  if (length < 3 || length >= capacity || path[1] != L':' ||
      (path[2] != L'\\' && path[2] != L'/'))
    return false;
  /* Explorer can start the daemon with a PATH from before WinGet installed FFmpeg. */
  memcpy(path + length, suffix, sizeof(suffix));
  return executable_path(path, ffmpeg_executable, sizeof(ffmpeg_executable));
}

static BOOL CALLBACK locate_ffmpeg(PINIT_ONCE once, PVOID parameter, PVOID *context) {
  (void)once;
  (void)context;
  bool found = false;
  ffmpeg_configured = parameter != NULL;
  if (parameter) {
    wchar_t *path = file_wide_path(parameter);
    if (path && path[0] && path[1] == L':' &&
        (path[2] == L'\\' || path[2] == L'/'))
      found = executable_path(path, ffmpeg_executable, sizeof(ffmpeg_executable));
    free(path);
  } else {
    found = spawn_find_in_path("ffmpeg", ffmpeg_executable, sizeof(ffmpeg_executable)) ||
            find_winget_ffmpeg() ||
            ffmpeg_setup_find_cached(ffmpeg_executable, sizeof(ffmpeg_executable));
  }
  if (!found)
    ffmpeg_executable[0] = '\0';
  return TRUE;
}

void spawn_media_tools_init_with_path(const char *configured_path) {
  static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
  InitOnceExecuteOnce(&once, locate_ffmpeg, (void *)configured_path, NULL);
}

static wchar_t *quote_windows_arg(wchar_t *out, const wchar_t *arg) {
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

static wchar_t *windows_command_line(const char *const argv[]) {
  wchar_t *line = malloc(32767 * sizeof(*line));
  if (!line)
    return NULL;
  wchar_t *cursor = line;
  for (size_t i = 0; argv[i]; ++i) {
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
    cursor = quote_windows_arg(cursor, value ? value : L"");
    free(value);
  }
  *cursor = L'\0';
  return line;
}

static DWORD start_process_with_handles(const wchar_t *exe, wchar_t *line,
                                        DWORD flags, HANDLE output,
                                        HANDLE ready, wchar_t *environment,
                                        PROCESS_INFORMATION *process) {
  SECURITY_ATTRIBUTES inheritable = {sizeof(inheritable), NULL, TRUE};
  HANDLE null_io = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (null_io == INVALID_HANDLE_VALUE)
    return GetLastError();
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(NULL, 1, 0, &size);
  LPPROC_THREAD_ATTRIBUTE_LIST attributes = size ? malloc(size) : NULL;
  bool initialized = attributes &&
                     InitializeProcThreadAttributeList(attributes, 1, 0, &size);
  DWORD error = ERROR_NOT_ENOUGH_MEMORY;
  if (attributes && !initialized)
    error = GetLastError();
  HANDLE handles[3] = {null_io};
  size_t handle_count = 1;
  if (output) handles[handle_count++] = output;
  if (ready) handles[handle_count++] = ready;
  if (initialized && UpdateProcThreadAttribute(attributes, 0,
          PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
          handle_count * sizeof(handles[0]), NULL, NULL)) {
    STARTUPINFOEXW startup = {
        .StartupInfo = {.cb = sizeof(startup), .dwFlags = STARTF_USESTDHANDLES,
                        .hStdInput = null_io, .hStdOutput = output ? output : null_io,
                        .hStdError = null_io},
        .lpAttributeList = attributes,
    };
    error = CreateProcessW(exe, line, NULL, NULL, TRUE,
        flags | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
        environment, NULL, &startup.StartupInfo,
        process) ? ERROR_SUCCESS : GetLastError();
  } else if (initialized) {
    error = GetLastError();
  }
  if (initialized)
    DeleteProcThreadAttributeList(attributes);
  free(attributes);
  CloseHandle(null_io);
  return error;
}

static DWORD start_process(const wchar_t *exe, wchar_t *line, DWORD flags,
                           PROCESS_INFORMATION *process) {
  return start_process_with_handles(exe, line, flags, NULL, NULL, NULL, process);
}

static bool stop_process_job(HANDLE job) {
  ULONGLONG start = GetTickCount64();
  bool terminated = false;
  do {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION counts;
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation,
                                   &counts, sizeof(counts), NULL))
      return false;
    if (counts.ActiveProcesses == 0)
      return true;
    if (!terminated) {
      if (!TerminateJobObject(job, 1))
        return false;
      terminated = true;
    }
    Sleep(20);
  } while (GetTickCount64() - start < 2000);
  return false;
}

static bool job_kill_on_close(HANDLE job, bool enabled) {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
  if (enabled)
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  return SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                 &limits, sizeof(limits)) != 0;
}

static bool absolute_windows_path(const wchar_t *path) {
  return (path[0] == L'\\' && path[1] == L'\\') ||
         (path[0] == L'/' && path[1] == L'/') ||
         (path[0] && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'));
}

static bool start_gui_job(const char *const argv[], HANDLE job, DWORD flags,
                          HANDLE output, HANDLE ready, wchar_t *environment,
                          PROCESS_INFORMATION *process) {
  wchar_t *exe = file_wide_path(argv[0]);
  wchar_t *line = windows_command_line(argv);
  bool started = exe && absolute_windows_path(exe) && line && job &&
      job_kill_on_close(job, true) &&
      start_process_with_handles(exe, line, flags | CREATE_SUSPENDED, output,
                                 ready, environment, process) == ERROR_SUCCESS;
  free(line);
  free(exe);
  if (!started)
    return false;
  if (AssignProcessToJobObject(job, process->hProcess) &&
      ResumeThread(process->hThread) != (DWORD)-1) {
    CloseHandle(process->hThread);
    return true;
  }
  TerminateProcess(process->hProcess, 1);
  CloseHandle(process->hThread);
  CloseHandle(process->hProcess);
  return false;
}

bool spawn_find_gui(char *out, size_t size) {
  wchar_t path[4096];
  DWORD length = GetEnvironmentVariableW(L"CDM_GUI_BINARY", path, _countof(path));
  if (length)
    return length < _countof(path) && absolute_windows_path(path) &&
           executable_path(path, out, size);
  length = GetModuleFileNameW(NULL, path, _countof(path));
  if (!length || length >= _countof(path))
    return false;
  wchar_t *slash = wcsrchr(path, L'\\');
  const wchar_t sibling[] = L"cdm-gui.exe";
  if (!slash || (size_t)(slash + 1 - path) + _countof(sibling) > _countof(path))
    return false;
  wcscpy(slash + 1, sibling);
  return executable_path(path, out, size);
}

static int launch_detached(const char *const argv[]) {
  wchar_t *exe = file_wide_path(argv[0]);
  wchar_t *line = windows_command_line(argv);
  PROCESS_INFORMATION process;
  bool started = exe && absolute_windows_path(exe) && line &&
      start_process(exe, line, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                    &process) == ERROR_SUCCESS;
  free(line);
  free(exe);
  if (!started)
    return -1;
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return 0;
}

int spawn_gui_detached(const char *path) {
  const char *argv[] = {path, NULL};
  return path && *path ? launch_detached(argv) : -1;
}

int spawn_daemon_detached(const char *path) {
  const char *argv[] = {path, "daemon", NULL};
  return path && *path ? launch_detached(argv) : -1;
}

static int parse_probe_version(const unsigned char *bytes, size_t used) {
  unsigned int version = 0;
  size_t offset = 0;
  while (offset < used && bytes[offset] >= '0' && bytes[offset] <= '9') {
    version = version * 10 + bytes[offset++] - '0';
    if (version > UINT16_MAX) return -1;
  }
  while (offset < used && isspace(bytes[offset])) ++offset;
  return version && offset == used ? (int)version : -1;
}

static int capture_probe_version(HANDLE output, HANDLE process, ULONGLONG deadline) {
  unsigned char bytes[64];
  size_t used = 0;
  for (;;) {
    ULONGLONG now = GetTickCount64();
    if (now >= deadline) return -1;
    DWORD state = WaitForSingleObject(process, 0);
    if (state != WAIT_OBJECT_0 && state != WAIT_TIMEOUT) return -1;
    DWORD available = 0;
    if (!PeekNamedPipe(output, NULL, 0, NULL, &available, NULL) &&
        GetLastError() != ERROR_BROKEN_PIPE)
      return -1;
    if (available) {
      DWORD received;
      if (available > sizeof(bytes) - used ||
          !ReadFile(output, bytes + used, available, &received, NULL))
        return -1;
      used += received;
    }
    if (state == WAIT_OBJECT_0) {
      DWORD exit_code;
      return GetExitCodeProcess(process, &exit_code) && exit_code == 0
                 ? parse_probe_version(bytes, used) : -1;
    }
    DWORD remaining = (DWORD)(deadline - now);
    WaitForSingleObject(process, remaining < 10 ? remaining : 10);
  }
}

int spawn_query_ipc_protocol(const char *path, int timeout_ms) {
  if (!path || !*path) return -1;
  ULONGLONG deadline = GetTickCount64() + (timeout_ms > 0 ? timeout_ms : 1500);
  SECURITY_ATTRIBUTES inheritable = {sizeof(inheritable), NULL, TRUE};
  HANDLE output, writer;
  if (!CreatePipe(&output, &writer, &inheritable, 0)) return -1;
  HANDLE job = CreateJobObjectW(NULL, NULL);
  PROCESS_INFORMATION process;
  const char *argv[] = {path, "--ipc-version", NULL};
  bool started = SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0) &&
      start_gui_job(argv, job, CREATE_NO_WINDOW, writer, NULL, NULL, &process);
  CloseHandle(writer);
  int version = started ? capture_probe_version(output, process.hProcess, deadline) : -1;
  if (job) CloseHandle(job);
  if (started) CloseHandle(process.hProcess);
  CloseHandle(output);
  return version;
}

static wchar_t *ready_environment(HANDLE ready) {
  const wchar_t key[] = L"CDM_BROWSER_READY_HANDLE=";
  wchar_t entry[64];
  if (swprintf(entry, _countof(entry), L"%ls%llu", key,
               (unsigned long long)(uintptr_t)ready) < 0)
    return NULL;
  wchar_t *original = GetEnvironmentStringsW();
  if (!original) return NULL;
  const wchar_t *end = original;
  while (*end) end += wcslen(end) + 1;
  size_t entry_size = wcslen(entry) + 1;
  wchar_t *block = malloc(((size_t)(end - original) + entry_size + 1) * sizeof(*block));
  if (block) {
    wchar_t *out = block;
    bool inserted = false;
    for (const wchar_t *var = original; *var; var += wcslen(var) + 1) {
      if (_wcsnicmp(var, key, _countof(key) - 1) == 0) continue;
      if (!inserted && _wcsicmp(entry, var) < 0) {
        memcpy(out, entry, entry_size * sizeof(*out));
        out += entry_size;
        inserted = true;
      }
      size_t count = wcslen(var) + 1;
      memcpy(out, var, count * sizeof(*out));
      out += count;
    }
    if (!inserted) {
      memcpy(out, entry, entry_size * sizeof(*out));
      out += entry_size;
    }
    *out = L'\0';
  }
  FreeEnvironmentStringsW(original);
  return block;
}

int spawn_browser_popup_detached(const char *gui_path, unsigned int offer_id) {
  if (!gui_path || !*gui_path) return -1;
  SECURITY_ATTRIBUTES inheritable = {sizeof(inheritable), NULL, TRUE};
  HANDLE ready = CreateEventW(&inheritable, TRUE, FALSE, NULL);
  if (!ready) return -1;
  wchar_t *environment = ready_environment(ready);
  HANDLE job = CreateJobObjectW(NULL, NULL);
  char id[16];
  snprintf(id, sizeof(id), "%u", offer_id);
  const char *argv[] = {gui_path, "--offer", id, NULL};
  PROCESS_INFORMATION process;
  int result = -1;
  if (environment && start_gui_job(argv, job,
          DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, NULL, ready, environment, &process)) {
    HANDLE signals[] = {ready, process.hProcess};
    if (WaitForMultipleObjects(2, signals, FALSE, 5000) == WAIT_OBJECT_0 &&
        job_kill_on_close(job, false)) {
      result = 0;
    } else if (!stop_process_job(job)) {
      LOG_WARN("Could not confirm browser popup process tree exited");
    }
    CloseHandle(process.hProcess);
  }
  if (job) CloseHandle(job);
  CloseHandle(ready);
  free(environment);
  return result;
}

static int wait_for_process(HANDLE process, const _Atomic bool *cancel,
                            const _Atomic bool *pause, int timeout_sec) {
  ULONGLONG limit = (ULONGLONG)timeout_sec * 1000;
  ULONGLONG start = GetTickCount64();
  for (;;) {
    if (process_interrupted(cancel, pause))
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

int spawn_windows_process(const char *const argv[], const _Atomic bool *cancel,
                          const _Atomic bool *pause, int timeout_sec) {
  if (process_interrupted(cancel, pause))
    return -2;
  wchar_t *exe = file_wide_path(argv[0]);
  wchar_t *line = windows_command_line(argv);
  HANDLE job = CreateJobObjectW(NULL, NULL);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  PROCESS_INFORMATION process;
  int result = -1;
  if (exe && line && job &&
      SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                              sizeof(limits)) &&
      start_process(exe, line, CREATE_SUSPENDED | CREATE_NO_WINDOW,
                    &process) == ERROR_SUCCESS) {
    if (AssignProcessToJobObject(job, process.hProcess)) {
      if (process_interrupted(cancel, pause))
        result = -2;
      else if (ResumeThread(process.hThread) != (DWORD)-1)
        result = wait_for_process(process.hProcess, cancel, pause, timeout_sec);
      if (!stop_process_job(job)) {
        LOG_WARN("Could not confirm external tool process tree exited");
        result = SPAWN_FFMPEG_CLEANUP_FAILED;
      }
    } else {
      /* The unassigned process has never executed user code. */
      TerminateProcess(process.hProcess, 1);
      if (WaitForSingleObject(process.hProcess, 2000) != WAIT_OBJECT_0)
        LOG_WARN("Could not confirm suspended external tool process exited");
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

bool spawn_ffmpeg_prepare(const _Atomic bool *cancel, const _Atomic bool *pause) {
  if (spawn_ffmpeg_available())
    return true;
  if (ffmpeg_configured)
    return false;

  static SRWLOCK lock = SRWLOCK_INIT;
  static bool attempted;
  while (!TryAcquireSRWLockExclusive(&lock)) {
    if (process_interrupted(cancel, pause))
      return false;
    Sleep(100);
  }
  if (!attempted && !process_interrupted(cancel, pause)) {
    int consent = ffmpeg_setup_consent();
    if (!consent) {
      char self[4096];
      get_self_exe_path(self, sizeof(self));
      const char *args[] = {self, "--ffmpeg-consent", NULL};
      consent = self[0] ? spawn_windows_process(args, cancel, pause, 180) : -1;
      if (consent == IDYES || consent == IDNO)
        (void)ffmpeg_setup_save_consent(consent);
    }
    if (consent == IDYES && !process_interrupted(cancel, pause) &&
        ffmpeg_setup_install(cancel, pause) &&
        ffmpeg_setup_find_cached(prepared_ffmpeg, sizeof(prepared_ffmpeg)))
      atomic_store(&prepared_ffmpeg_ready, true);
    attempted = (consent == IDYES || consent == IDNO) &&
                !process_interrupted(cancel, pause);
  }
  ReleaseSRWLockExclusive(&lock);
  return atomic_load(&prepared_ffmpeg_ready);
}

int spawn_scanner(const char *command, const char *scanner_args,
                  const char *file_path, const _Atomic bool *cancel,
                  const _Atomic bool *pause, int timeout_sec) {
  if (!command || !*command || !scanner_args || !file_path || !*file_path ||
      timeout_sec < 1 || strlen(scanner_args) >= 2048)
    return -1;
  if (process_interrupted(cancel, pause))
    return -2;
  char executable[4096], args[2048];
  if (!spawn_find_in_path(command, executable, sizeof(executable)))
    return -1;
  memcpy(args, scanner_args, strlen(scanner_args) + 1);
  char *parts[32] = {executable};
  int count = split_scanner_args(args, parts);
  if (count < 0)
    return -1;
  const char *argv[32] = {0};
  for (int i = 0; i <= count; ++i) argv[i] = parts[i];
  argv[count + 1] = file_path;
  int result = spawn_windows_process(argv, cancel, pause, timeout_sec);
  return result == SPAWN_FFMPEG_CLEANUP_FAILED ? -1 : result;
}

static DWORD start_queue_command(const char *argument) {
  char command[512], executable[4096];
  const char *argv[32] = {0};
  if (!argument || strlen(argument) >= sizeof(command))
    return ERROR_INVALID_PARAMETER;
  argument += strspn(argument, " \t");
  if (!*argument)
    return ERROR_INVALID_PARAMETER;

  wchar_t *wide = file_wide_path(argument);
  if (!wide)
    return ERROR_INVALID_PARAMETER;
  int count = 0;
  wchar_t **parts = CommandLineToArgvW(wide, &count);
  free(wide);
  if (!parts)
    return ERROR_INVALID_PARAMETER;

  DWORD error = ERROR_INVALID_PARAMETER;
  if (count > 0 && count < (int)_countof(argv) && parts[0][0]) {
    size_t used = 0;
    for (int i = 0; i < count; ++i) {
      if (used == sizeof(command))
        goto done;
      int written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, parts[i], -1,
                                       command + used, (int)(sizeof(command) - used),
                                       NULL, NULL);
      if (!written)
        goto done;
      argv[i] = command + used;
      used += (size_t)written;
    }
    if (!spawn_find_in_path(argv[0], executable, sizeof(executable))) {
      error = ERROR_FILE_NOT_FOUND;
      goto done;
    }
    argv[0] = executable;
    wchar_t *exe = file_wide_path(executable);
    wchar_t *line = windows_command_line(argv);
    if (exe && line) {
      PROCESS_INFORMATION process;
      error = start_process(exe, line, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                            &process);
      if (error == ERROR_SUCCESS) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
      }
    }
    free(line);
    free(exe);
  }
done:
  LocalFree(parts);
  return error;
}

static DWORD request_power_action(bool power_off) {
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  if (getenv("CDM_TEST_DENY_POWER_ACTIONS"))
    return ERROR_ACCESS_DENIED;
#endif
  LUID shutdown_privilege;
  if (!LookupPrivilegeValueW(NULL, L"SeShutdownPrivilege", &shutdown_privilege))
    return GetLastError();
  HANDLE token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
    return GetLastError();

  TOKEN_PRIVILEGES enabled = {1, {{shutdown_privilege, SE_PRIVILEGE_ENABLED}}};
  TOKEN_PRIVILEGES previous = {0};
  DWORD previous_size;
  BOOL adjusted = AdjustTokenPrivileges(token, FALSE, &enabled, sizeof(previous),
                                        &previous, &previous_size);
  DWORD error = GetLastError();
  if (!adjusted && error == ERROR_SUCCESS)
    error = ERROR_GEN_FAILURE;
  if (adjusted && error == ERROR_SUCCESS) {
    SetLastError(ERROR_SUCCESS);
    BOOL requested = power_off
        ? ExitWindowsEx(EWX_POWEROFF, SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_FLAG_PLANNED)
        : SetSuspendState(FALSE, FALSE, FALSE);
    if (!requested) {
      error = GetLastError();
      if (error == ERROR_SUCCESS)
        error = ERROR_GEN_FAILURE;
    }
  }
  if (adjusted && previous.PrivilegeCount) {
    BOOL restored = AdjustTokenPrivileges(token, FALSE, &previous, 0, NULL, NULL);
    DWORD restore_error = GetLastError();
    if (!restored && restore_error == ERROR_SUCCESS)
      restore_error = ERROR_GEN_FAILURE;
    if (restore_error != ERROR_SUCCESS) {
      LOG_ERROR("Could not restore the Windows shutdown privilege (error %lu)", restore_error);
      if (error == ERROR_SUCCESS)
        error = restore_error;
    }
  }
  CloseHandle(token);
  return error;
}

int spawn_post_action(const char *action, const char *argument) {
  DWORD error = ERROR_INVALID_PARAMETER;
  if (action && strcmp(action, "command") == 0)
    error = start_queue_command(argument);
  else if (action && strcmp(action, "shutdown") == 0)
    error = request_power_action(true);
  else if (action && strcmp(action, "sleep") == 0)
    error = request_power_action(false);
  return error <= INT_MAX ? (int)error : ERROR_GEN_FAILURE;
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

#include <spawn.h>
#include <sys/stat.h>
#include <signal.h>
#include <time.h>
#include <limits.h>
#include <stdint.h>
#include "thread.h"
extern char **environ;

static void locate_ffmpeg(const char *configured_path) {
  if (configured_path) {
    char resolved[PATH_MAX];
    if (configured_path[0] == '/' && realpath(configured_path, resolved) &&
        executable_file(resolved) && strlen(resolved) < sizeof(ffmpeg_executable))
      strcpy(ffmpeg_executable, resolved);
    return;
  }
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
    if (length < sizeof(candidate) && n >= 0 && (size_t)n < sizeof(candidate) &&
        realpath(candidate, resolved) && executable_file(resolved) &&
        strlen(resolved) < sizeof(candidate)) {
      strcpy(ffmpeg_executable, resolved); return;
    }
    if (!end) break;
    start = end + 1;
  }
}

void spawn_media_tools_init_with_path(const char *configured_path) {
  static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  static bool initialized;
  pthread_mutex_lock(&mutex);
  if (!initialized) {
    locate_ffmpeg(configured_path);
    initialized = true;
  }
  pthread_mutex_unlock(&mutex);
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
  if (process_interrupted(cancel, pause))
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
    bool interrupted = process_interrupted(cancel, pause);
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

static int run_process(char *const argv[], const _Atomic bool *cancel,
                       const _Atomic bool *pause, int timeout_sec) {
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0) return -1;
  int error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  if (!error) error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  if (!error) error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  pid_t pid = -1;
  if (!error) error = posix_spawn(&pid, argv[0], &actions, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  if (error) return -1;
  uint64_t start = monotonic_ms();
  int status = 0, result = 0;
  for (;;) {
    pid_t got = waitpid(pid, &status, WNOHANG);
    if (got == pid) break;
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) { result = -1; break; }
    bool interrupted = process_interrupted(cancel, pause);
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

#endif

void spawn_media_tools_init(void) {
  spawn_media_tools_init_with_path(NULL);
}

bool spawn_ffmpeg_available(void) {
  spawn_media_tools_init();
#ifdef _WIN32
  if (atomic_load(&prepared_ffmpeg_ready))
    return true;
#endif
  return ffmpeg_executable[0] != '\0';
}

static int run_ffmpeg(const char *input, const char *audio, const char *output,
                       const _Atomic bool *cancel, const _Atomic bool *pause,
                       int timeout_sec, bool transcode_audio) {
  if (!input || !*input || !output || !*output || timeout_sec < 1 ||
      !spawn_ffmpeg_available())
    return -1;
  if (process_interrupted(cancel, pause))
    return -2;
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
#ifdef _WIN32
  const char *arguments[_countof(opus_argv)] = {0};
  for (size_t i = 0; chosen_argv[i]; ++i) arguments[i] = chosen_argv[i];
  if (atomic_load(&prepared_ffmpeg_ready))
    arguments[0] = prepared_ffmpeg;
  return spawn_windows_process(arguments, cancel, pause, timeout_sec);
#else
  return run_process(chosen_argv, cancel, pause, timeout_sec);
#endif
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
