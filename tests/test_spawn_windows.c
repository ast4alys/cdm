// SPDX-License-Identifier: MIT
#include "spawn.h"

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <windows.h>

static bool utf8(const wchar_t *arg, char *out, int size) {
  return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arg, -1,
                             out, size, NULL, NULL) != 0;
}

static bool write_pid(const wchar_t *path) {
  FILE *file = NULL;
  if (_wfopen_s(&file, path, L"wb") != 0)
    return false;
  bool ok = fprintf(file, "%lu\n", GetCurrentProcessId()) > 0;
  return fclose(file) == 0 && ok;
}

static int hold_output(const wchar_t *output) {
  HANDLE file = CreateFileW(output, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  if (file == INVALID_HANDLE_VALUE)
    return 90;
  if (write_pid(L"child.pid"))
    Sleep(15000);
  CloseHandle(file);
  return 91;
}

static int record_queue_command(int argc, wchar_t **argv) {
  FILE *record = NULL;
  if (_wfopen_s(&record, argv[2], L"ab") != 0)
    return 92;
  bool ok = true;
  for (int i = 3; i < argc; ++i) {
    char arg[4096];
    if (!utf8(argv[i], arg, sizeof(arg)) || fprintf(record, "%s\n", arg) < 0) {
      ok = false;
      break;
    }
  }
  fputs("queue-command-fixture-stdout\n", stdout);
  fputs("queue-command-fixture-stderr\n", stderr);
  return fclose(record) == 0 && ok ? 0 : 93;
}

static int fake_probe(void) {
  wchar_t mode[16] = L"";
  GetEnvironmentVariableW(L"CDM_FIXTURE_PROBE", mode, _countof(mode));
  fputs("probe diagnostics\n", stderr);
  if (wcscmp(mode, L"mismatch") == 0) {
    puts("20");
  } else if (wcscmp(mode, L"malformed") == 0) {
    puts("21 trailing prose");
  } else if (wcscmp(mode, L"large") == 0) {
    for (int i = 0; i < 4096; ++i) puts("21");
  } else {
    puts("21");
    fflush(stdout);
    if (wcscmp(mode, L"timeout") == 0) Sleep(15000);
    if (wcscmp(mode, L"bad-exit") == 0) return 1;
  }
  return 0;
}

static int fake_popup(wchar_t **argv) {
  wchar_t mode[16] = L"", value[64];
  GetEnvironmentVariableW(L"CDM_FIXTURE_POPUP", mode, _countof(mode));
  if (!GetEnvironmentVariableW(L"CDM_BROWSER_READY_HANDLE", value, _countof(value)))
    return 100;
  HANDLE ready = (HANDLE)(uintptr_t)_wcstoui64(value, NULL, 10);
  if (!write_pid(L"popup.pid")) return 101;
  fputs("popup fixture stdout\n", stdout);
  fputs("popup fixture stderr\n", stderr);
  fflush(stdout);
  if (wcscmp(mode, L"early") == 0) return 0;
  if (wcscmp(mode, L"hold") == 0) {
    wchar_t command[4096];
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child;
    if (swprintf(command, _countof(command), L"\"%ls\" child popup-child.tmp", argv[0]) < 0 ||
        !CreateProcessW(argv[0], command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &child))
      return 102;
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    Sleep(15000);
  } else if (!SetEvent(ready)) {
    return 103;
  } else if (wcscmp(mode, L"ready-hold") == 0) {
    Sleep(3000);
  }
  CloseHandle(ready);
  return 0;
}

int wmain(int argc, wchar_t **argv) {
  if (argc == 1 && GetEnvironmentVariableW(L"CDM_FIXTURE_DESKTOP", NULL, 0)) {
    fputs("desktop fixture stdout\n", stdout);
    return write_pid(L"desktop.pid") ? 0 : 1;
  }
  if (argc == 2 && wcscmp(argv[1], L"--ipc-version") == 0)
    return fake_probe();
  if (argc == 3 && wcscmp(argv[1], L"--offer") == 0)
    return fake_popup(argv);
  if (argc == 4 && (wcscmp(argv[1], L"gui-probe") == 0 ||
                    wcscmp(argv[1], L"gui-popup") == 0)) {
    char path[4096];
    if (!utf8(argv[2], path, sizeof(path))) return 1;
    int number = _wtoi(argv[3]);
    int result = wcscmp(argv[1], L"gui-probe") == 0
        ? spawn_query_ipc_protocol(path, number)
        : spawn_browser_popup_detached(path, (unsigned int)number);
    printf("%d\n", result);
    return 0;
  }
  if (argc == 3 && wcscmp(argv[1], L"child") == 0)
    return hold_output(argv[2]);
  if (argc >= 3 && wcscmp(argv[1], L"post-action") == 0)
    return record_queue_command(argc, argv);
  return 1;
}
