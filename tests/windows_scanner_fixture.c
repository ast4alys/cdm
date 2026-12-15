// SPDX-License-Identifier: MIT
#include "spawn.h"

#include <process.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <windows.h>

static int record_args(const wchar_t *path, int argc, wchar_t **argv) {
  FILE *out = NULL;
  const wchar_t *mode = wcscmp(argv[1], L"gate-companion") == 0 ? L"ab" : L"wb";
  if (_wfopen_s(&out, path, mode) != 0)
    return -1;
  bool ok = true;
  for (int i = 3; i < argc; ++i) {
    char utf8[4096];
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[i], -1,
                                    utf8, sizeof(utf8), NULL, NULL);
    if (!bytes || fprintf(out, "%s\n", utf8) < 0) {
      ok = false;
      break;
    }
  }
  return fclose(out) == 0 && ok ? 0 : -1;
}

static bool write_pid(const wchar_t *path) {
  FILE *out = NULL;
  if (_wfopen_s(&out, path, L"wb") != 0)
    return false;
  bool ok = fprintf(out, "%lu\n", GetCurrentProcessId()) > 0;
  return fclose(out) == 0 && ok;
}

static bool utf8(const wchar_t *arg, char *out, int size) {
  return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arg, -1,
                             out, size, NULL, NULL) != 0;
}

typedef struct {
  const wchar_t *marker;
  _Atomic bool *flag;
} Trigger;

static unsigned __stdcall interrupt_when_ready(void *context) {
  const Trigger *trigger = context;
  for (unsigned i = 0; i < 500; ++i) {
    WIN32_FILE_ATTRIBUTE_DATA status;
    if (GetFileAttributesExW(trigger->marker, GetFileExInfoStandard, &status) &&
        status.nFileSizeLow > 0) {
      atomic_store(trigger->flag, true);
      return 0;
    }
    Sleep(10);
  }
  return 1;
}

static int run_api(int argc, wchar_t **argv) {
  char executable[4096], arguments[2048], output[1024];
  if (argc != 7 || !utf8(argv[2], executable, sizeof(executable)) ||
      !utf8(argv[3], arguments, sizeof(arguments)) ||
      !utf8(argv[4], output, sizeof(output)))
    return 92;
  int expected = _wtoi(argv[5]);
  _Atomic bool interrupted = false;
  Trigger trigger = {argv[6], &interrupted};
  HANDLE signal = NULL;
  if (expected == -2) {
    signal = (HANDLE)_beginthreadex(NULL, 0, interrupt_when_ready, &trigger, 0, NULL);
    if (!signal)
      return 93;
  }
  int result = spawn_scanner(executable, arguments, output, &interrupted, NULL,
                             expected == 124 ? 2 : 6);
  if (signal) {
    WaitForSingleObject(signal, 6000);
    CloseHandle(signal);
  }
  printf("%d\n", result);
  return result == expected ? 0 : 94;
}

static bool launch_child(const wchar_t *marker) {
  wchar_t executable[1024], command[4096];
  DWORD length = GetModuleFileNameW(NULL, executable, _countof(executable));
  if (!length || length >= _countof(executable) ||
      swprintf(command, _countof(command), L"\"%ls\" child \"%ls\"",
               executable, marker) < 0)
    return false;
  STARTUPINFOW startup = {.cb = sizeof(startup)};
  PROCESS_INFORMATION child;
  if (!CreateProcessW(executable, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                      NULL, NULL, &startup, &child))
    return false;
  CloseHandle(child.hThread);
  CloseHandle(child.hProcess);
  return true;
}

int wmain(int argc, wchar_t **argv) {
  if (argc >= 2 && wcscmp(argv[1], L"api") == 0)
    return run_api(argc, argv);
  if (argc == 3 && wcscmp(argv[1], L"child") == 0) {
    if (!write_pid(argv[2]))
      return 95;
    Sleep(15000);
    return 96;
  }
  if (argc < 4 || record_args(argv[2], argc, argv) != 0)
    return 91;
  fputs("scanner-fixture-stdout\n", stdout);
  fputs("scanner-fixture-stderr\n", stderr);
  if (wcscmp(argv[1], L"clean") == 0)
    return 0;
  if (wcscmp(argv[1], L"timeout-verdict") == 0)
    return 124;
  bool dash_audio = wcsstr(argv[argc - 1], L".mp4.audio") != NULL;
  if (wcscmp(argv[1], L"companion") == 0)
    return dash_audio || wcsstr(argv[argc - 1], L"companion.aac") ? 7 : 0;
  bool gate_companion = wcscmp(argv[1], L"gate-companion") == 0;
  if (gate_companion && !dash_audio)
    return 0;
  if (wcscmp(argv[1], L"hold") == 0) {
    if (argc != 6 || !write_pid(argv[3]) || !launch_child(argv[4]))
      return 97;
    Sleep(15000);
  } else if (gate_companion || wcscmp(argv[1], L"gate-reject") == 0) {
    if (argc != 5)
      return 98;
    for (unsigned i = 0; i < 800; ++i) {
      if (GetFileAttributesW(argv[3]) != INVALID_FILE_ATTRIBUTES)
        return gate_companion ? 0 : 7;
      Sleep(10);
    }
  }
  return 7;
}
