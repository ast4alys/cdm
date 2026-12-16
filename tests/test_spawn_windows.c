// SPDX-License-Identifier: MIT
#include "spawn.h"
#include "../src/utils/config.h"

#include <process.h>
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

static bool child_pid_is_ready(void) {
  WIN32_FILE_ATTRIBUTE_DATA marker;
  return GetFileAttributesExW(L"child.pid", GetFileExInfoStandard, &marker) &&
         marker.nFileSizeLow > 0;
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

static int fake_ffmpeg(int argc, wchar_t **argv) {
  FILE *record = NULL;
  if (_wfopen_s(&record, L"argv.txt", L"wb") != 0)
    return 92;
  for (int i = 0; i < argc; ++i) {
    char arg[4096];
    if (!utf8(argv[i], arg, sizeof(arg)) || fprintf(record, "%s\n", arg) < 0) {
      fclose(record);
      return 93;
    }
  }
  if (fclose(record) != 0)
    return 94;
  wchar_t mode[16];
  if (!GetEnvironmentVariableW(L"CDM_FIXTURE_MODE", mode, _countof(mode)))
    return 0;
  if (wcscmp(mode, L"partial") == 0 || wcscmp(mode, L"mux") == 0) {
    FILE *output = NULL;
    if (_wfopen_s(&output, argv[argc - 1], L"wb") != 0)
      return 91;
    const char *bytes = wcscmp(mode, L"mux") == 0 ? "fakeftyp" : "partial";
    bool ok = fputs(bytes, output) >= 0;
    ok = fclose(output) == 0 && ok;
    return ok && wcscmp(mode, L"mux") == 0 ? 0 : 7;
  }
  if (wcscmp(mode, L"failure") == 0)
    return 7;
  if (wcscmp(mode, L"hold") != 0 && wcscmp(mode, L"exit") != 0)
    return 95;

  wchar_t command[4096];
  if (!write_pid(L"parent.pid") ||
      swprintf(command, _countof(command), L"\"%ls\" child \"%ls\"",
               argv[0], argv[argc - 1]) < 0)
    return 96;
  STARTUPINFOW startup = {.cb = sizeof(startup)};
  PROCESS_INFORMATION child;
  if (!CreateProcessW(argv[0], command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                      NULL, NULL, &startup, &child))
    return 97;
  CloseHandle(child.hThread);
  CloseHandle(child.hProcess);
  if (wcscmp(mode, L"exit") == 0) {
    for (unsigned i = 0; i < 200; ++i) {
      if (child_pid_is_ready())
        return 0;
      Sleep(10);
    }
    return 98;
  }
  Sleep(15000);
  return 99;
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

static unsigned __stdcall interrupt_when_ready(void *context) {
  _Atomic bool *flag = context;
  for (unsigned i = 0; i < 400; ++i) {
    if (child_pid_is_ready()) {
      atomic_store(flag, true);
      return 0;
    }
    Sleep(10);
  }
  return 1;
}

static int run_api(int argc, wchar_t **argv) {
  char config_path[4096], input[4096], audio[4096], output[4096];
  if (argc != 7 || !utf8(argv[2], config_path, sizeof(config_path)) ||
      !utf8(argv[3], input, sizeof(input)) || !utf8(argv[4], audio, sizeof(audio)) ||
      !utf8(argv[5], output, sizeof(output)))
    return 89;
  config_init(config_path);
  DownloadManagerConfig config;
  config_get(&config);
  spawn_media_tools_init_with_path(config.ffmpeg_path_configured
                                      ? config.ffmpeg_path : NULL);
  bool available = spawn_ffmpeg_available();
  if (wcscmp(argv[1], L"cache") == 0) {
    SetEnvironmentVariableW(L"PATH", NULL);
    spawn_media_tools_init();
  }
  if (wcscmp(argv[1], L"launch-failure") == 0 &&
      !MoveFileW(L"ffmpeg.exe", L"previous-ffmpeg.exe"))
    return 88;
  _Atomic bool cancel = wcscmp(argv[1], L"pre-cancel") == 0, pause = false;
  HANDLE trigger = NULL;
  if (wcscmp(argv[1], L"cancel") == 0)
    trigger = (HANDLE)_beginthreadex(NULL, 0, interrupt_when_ready, &cancel, 0, NULL);
  if (wcscmp(argv[1], L"pause") == 0)
    trigger = (HANDLE)_beginthreadex(NULL, 0, interrupt_when_ready, &pause, 0, NULL);
  if (!trigger &&
      (wcscmp(argv[1], L"cancel") == 0 || wcscmp(argv[1], L"pause") == 0))
    return 87;
  int timeout = _wtoi(argv[6]);
  bool prepare_opus = wcscmp(argv[1], L"prepare-opus") == 0;
  int result;
  if (wcscmp(argv[1], L"prepare") == 0)
    result = spawn_ffmpeg_prepare(&cancel, &pause) ? 0 : -1;
  else if (wcscmp(argv[1], L"merge") == 0)
    result = spawn_ffmpeg_merge(input, audio, output, &cancel, &pause, timeout);
  else if (prepare_opus || wcscmp(argv[1], L"opus") == 0) {
    if (prepare_opus)
      (void)spawn_ffmpeg_prepare(&cancel, &pause);
    result = spawn_ffmpeg_merge_opus(input, audio, output, &cancel, &pause, timeout);
  } else
    result = spawn_ffmpeg_remux(input, output, &cancel, &pause, timeout);
  if (trigger) {
    WaitForSingleObject(trigger, INFINITE);
    CloseHandle(trigger);
  }
  printf("%d %d %d\n", available, spawn_ffmpeg_available(), result);
  return 0;
}

int wmain(int argc, wchar_t **argv) {
  if (argc == 2 && wcscmp(argv[1], L"--ffmpeg-consent") == 0) {
    FILE *marker = NULL;
    if (_wfopen_s(&marker, L"ffmpeg-prompt.txt", L"wb") != 0 || fclose(marker) != 0)
      return IDCANCEL;
    return GetEnvironmentVariableW(L"CDM_FIXTURE_ACCEPT_FFMPEG", NULL, 0) ? IDYES : IDNO;
  }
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
  if (argc > 1 && wcscmp(argv[1], L"-nostdin") == 0)
    return fake_ffmpeg(argc, argv);
  if (argc == 3 && wcscmp(argv[1], L"child") == 0)
    return hold_output(argv[2]);
  if (argc >= 3 && wcscmp(argv[1], L"post-action") == 0)
    return record_queue_command(argc, argv);
  return run_api(argc, argv);
}
