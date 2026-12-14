// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "tray.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include "file_io_windows.h"
#include "../utils/log.h"

#include <stdlib.h>
#include <string.h>

#define TRAY_WINDOW_CLASS L"cdm.daemon.tray"
#define TRAY_CALLBACK (WM_APP + 1)
#define TRAY_ICON_ID 1
#define TRAY_MAX_ITEMS 32
#define NOTICE_CAPACITY 8

typedef struct {
  wchar_t title[64];
  wchar_t body[256];
  bool urgent;
} TrayNotice;

/* Only the daemon owner thread uses these window, menu, and shell handles. */
static struct {
  HWND window;
  HMENU menu;
  HINSTANCE instance;
  UINT taskbar_created;
  bool icon_added;
  bool restore_icon;
  bool open_menu;
  bool restore_focus;
  POINT menu_point;
  wchar_t tooltip[128];
  size_t item_count;
  TrayMenuItem items[TRAY_MAX_ITEMS];
} tray;

/* Workers publish owned text. The owner drains it during tray_poll(). */
static SRWLOCK notice_lock = SRWLOCK_INIT;
static struct {
  bool accepting;
  size_t head, count;
  TrayNotice items[NOTICE_CAPACITY];
} notices;

#ifdef CDM_ENABLE_TEST_FAILPOINTS
#define TRAY_TEST_SELECT (WM_APP + 2)
typedef enum { TRAY_REAL, TRAY_FIXTURE_QUIET, TRAY_FIXTURE_REJECT } TrayFixture;
static TrayFixture fixture;
static bool fixture_icon_added;

static bool fixture_shell(DWORD message, const NOTIFYICONDATAW *data) {
  if (message == NIM_ADD) {
    if (fixture_icon_added)
      return false;
    fixture_icon_added = true;
    LOG_INFO("Tray fixture: icon added");
  } else if (message == NIM_DELETE) {
    fixture_icon_added = false;
    LOG_INFO("Tray fixture: icon removed");
  } else if (message == NIM_MODIFY && (data->uFlags & NIF_INFO)) {
    LOG_INFO("Tray fixture: shell rejected notification");
    return false;
  }
  return fixture_icon_added || message == NIM_DELETE;
}
#endif

static bool shell_icon(DWORD message, NOTIFYICONDATAW *data) {
  data->cbSize = sizeof(*data);
  data->hWnd = tray.window;
  data->uID = TRAY_ICON_ID;
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  if (fixture)
    return fixture_shell(message, data);
#endif
  return Shell_NotifyIconW(message, data) != FALSE;
}

static void accept_notices(bool accept) {
  AcquireSRWLockExclusive(&notice_lock);
  notices.accepting = accept;
  if (!accept)
    notices.head = notices.count = 0;
  ReleaseSRWLockExclusive(&notice_lock);
}

static void restore_icon(void) {
  accept_notices(false);
  NOTIFYICONDATAW data = {0};
  if (tray.icon_added)
    (void)shell_icon(NIM_DELETE, &data);
  data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  data.uCallbackMessage = TRAY_CALLBACK;
  data.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
  wcscpy_s(data.szTip, _countof(data.szTip), tray.tooltip);
  tray.icon_added = data.hIcon && shell_icon(NIM_ADD, &data);
  if (tray.icon_added) {
    data.uVersion = NOTIFYICON_VERSION_4;
    if (!shell_icon(NIM_SETVERSION, &data)) {
      (void)shell_icon(NIM_DELETE, &data);
      tray.icon_added = false;
    }
  }
  accept_notices(tray.icon_added);
}

static LRESULT CALLBACK tray_window_proc(HWND window, UINT message,
                                         WPARAM wparam, LPARAM lparam) {
  if (message == tray.taskbar_created) {
    tray.restore_icon = true;
    return 0;
  }
  switch (message) {
  case TRAY_CALLBACK:
    if (HIWORD(lparam) == TRAY_ICON_ID && LOWORD(lparam) == WM_CONTEXTMENU) {
      tray.menu_point = (POINT){GET_X_LPARAM(wparam), GET_Y_LPARAM(wparam)};
      tray.open_menu = true;
    }
    return 0;
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  case TRAY_TEST_SELECT:
    if (!fixture)
      break;
    /* Inject the same selection message delivered by the native menu. */
    message = WM_MENUCOMMAND;
    lparam = (LPARAM)tray.menu;
    break;
#endif
  case WM_UNINITMENUPOPUP:
    if ((HMENU)wparam == tray.menu)
      tray.restore_focus = true;
    break;
  case WM_CLOSE:
    return 0;
  }
  if (message == WM_MENUCOMMAND && (HMENU)lparam == tray.menu &&
      wparam < tray.item_count) {
    const TrayMenuItem *item = &tray.items[wparam];
    if (item->enabled && item->activate)
      item->activate(item->user_data);
    return 0;
  }
  return DefWindowProcW(window, message, wparam, lparam);
}

static bool visible_window_station(void) {
  USEROBJECTFLAGS flags;
  return GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS,
                                  &flags, sizeof(flags), NULL) &&
         (flags.dwFlags & WSF_VISIBLE);
}

int tray_init(const char *icon_path) {
  (void)icon_path;
  if (tray.window)
    return 0;
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  const char *mode = getenv("CDM_TEST_TRAY");
  if (mode && strcmp(mode, "quiet") == 0)
    fixture = TRAY_FIXTURE_QUIET;
  else if (mode && strcmp(mode, "reject") == 0)
    fixture = TRAY_FIXTURE_REJECT;
  else
    fixture = TRAY_REAL;
  if (!fixture && !visible_window_station())
    return -1;
#else
  if (!visible_window_station())
    return -1;
#endif
  tray.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
  if (!tray.taskbar_created)
    return -1;
  tray.instance = GetModuleHandleW(NULL);
  WNDCLASSW cls = {.lpfnWndProc = tray_window_proc,
                   .hInstance = tray.instance,
                   .lpszClassName = TRAY_WINDOW_CLASS};
  if (!RegisterClassW(&cls))
    return -1;
  /* A hidden top-level window receives Explorer's taskbar broadcast. */
  tray.window = CreateWindowExW(WS_EX_TOOLWINDOW, TRAY_WINDOW_CLASS, L"cdm",
                               WS_POPUP, 0, 0, 0, 0, NULL, NULL, tray.instance, NULL);
  if (!tray.window) {
    UnregisterClassW(TRAY_WINDOW_CLASS, tray.instance);
    return -1;
  }
  wcscpy_s(tray.tooltip, _countof(tray.tooltip), L"cdm - No active downloads");
  tray.restore_icon = true;
  return 0;
}

void tray_set_menu(const TrayMenuItem *items, size_t count) {
  if (!tray.window || (count && !items) || count > TRAY_MAX_ITEMS)
    return;
  HMENU menu = CreatePopupMenu();
  if (!menu)
    return;
  MENUINFO info = {.cbSize = sizeof(info), .fMask = MIM_STYLE,
                   .dwStyle = MNS_MODELESS | MNS_AUTODISMISS | MNS_NOTIFYBYPOS};
  bool ok = SetMenuInfo(menu, &info) != FALSE;
  for (size_t i = 0; ok && i < count; ++i) {
    bool has_label = items[i].label && *items[i].label;
    wchar_t *label = has_label ? file_wide_path(items[i].label) : NULL;
    ok = (!has_label || label) &&
         AppendMenuW(menu, MF_STRING | (items[i].enabled ? MF_ENABLED : MF_GRAYED),
                     (UINT_PTR)(i + 1), label ? label : L"");
    free(label);
  }
  if (!ok) {
    DestroyMenu(menu);
    return;
  }
  if (tray.menu) {
    EndMenu();
    DestroyMenu(tray.menu);
  }
  tray.menu = menu;
  tray.item_count = count;
  for (size_t i = 0; i < count; ++i) {
    tray.items[i] = items[i];
    tray.items[i].label = NULL;
  }
}

void tray_set_progress(uint64_t received, uint64_t total) {
  if (!tray.window)
    return;
  NOTIFYICONDATAW data = {.uFlags = NIF_TIP | NIF_SHOWTIP};
  if (total)
    swprintf(data.szTip, _countof(data.szTip), L"cdm - %llu of %llu bytes downloaded",
             (unsigned long long)received, (unsigned long long)total);
  else if (received)
    swprintf(data.szTip, _countof(data.szTip), L"cdm - %llu bytes downloaded",
             (unsigned long long)received);
  else
    wcscpy_s(data.szTip, _countof(data.szTip), L"cdm - No active downloads");
  if (wcscmp(data.szTip, tray.tooltip) != 0) {
    wcscpy_s(tray.tooltip, _countof(tray.tooltip), data.szTip);
    if (tray.icon_added)
      (void)shell_icon(NIM_MODIFY, &data);
  }
}

static bool copy_notice_text(wchar_t *out, size_t capacity, const char *text) {
  if (!*text) {
    *out = L'\0';
    return true;
  }
  wchar_t *wide = file_wide_path(text);
  if (!wide)
    return false;
  wcsncpy_s(out, capacity, wide, _TRUNCATE);
  size_t length = wcslen(out);
  if (length && IS_HIGH_SURROGATE(out[length - 1]))
    out[length - 1] = L'\0';
  free(wide);
  return true;
}

bool tray_notify(const char *title, const char *body, bool urgent) {
  TrayNotice notice = {.urgent = urgent};
  if (!title || !body ||
      !copy_notice_text(notice.title, _countof(notice.title), title) ||
      !copy_notice_text(notice.body, _countof(notice.body), body))
    return false;
  AcquireSRWLockExclusive(&notice_lock);
  bool queued = notices.accepting && notices.count < NOTICE_CAPACITY;
  if (queued) {
    size_t tail = (notices.head + notices.count) % NOTICE_CAPACITY;
    notices.items[tail] = notice;
    ++notices.count;
  }
  ReleaseSRWLockExclusive(&notice_lock);
  return queued;
}

static bool shell_accepts_notices(void) {
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  if (fixture == TRAY_FIXTURE_QUIET) {
    LOG_INFO("Tray fixture: quiet time suppressed notification");
    return false;
  }
  if (fixture == TRAY_FIXTURE_REJECT)
    return true;
#endif
  QUERY_USER_NOTIFICATION_STATE state;
  return SUCCEEDED(SHQueryUserNotificationState(&state)) &&
         state == QUNS_ACCEPTS_NOTIFICATIONS;
}

static void deliver_notice(void) {
  TrayNotice notice;
  AcquireSRWLockExclusive(&notice_lock);
  bool pending = notices.count != 0;
  if (pending) {
    notice = notices.items[notices.head];
    notices.head = (notices.head + 1) % NOTICE_CAPACITY;
    --notices.count;
  }
  ReleaseSRWLockExclusive(&notice_lock);
  if (!pending || !shell_accepts_notices())
    return;
  NOTIFYICONDATAW data = {.uFlags = NIF_INFO,
                         .dwInfoFlags = NIIF_RESPECT_QUIET_TIME |
                                        (notice.urgent ? NIIF_ERROR : NIIF_INFO)};
  wcscpy_s(data.szInfoTitle, _countof(data.szInfoTitle), notice.title);
  wcscpy_s(data.szInfo, _countof(data.szInfo), notice.body);
  (void)shell_icon(NIM_MODIFY, &data);
}

void tray_poll(void) {
  if (!tray.window)
    return;
  MSG message;
  for (int i = 0; i < 32 && PeekMessageW(&message, NULL, 0, 0, PM_REMOVE); ++i) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  if (tray.restore_icon) {
    tray.restore_icon = false;
    restore_icon();
  }
  if (tray.restore_focus) {
    tray.restore_focus = false;
    NOTIFYICONDATAW data = {0};
    if (tray.icon_added)
      (void)shell_icon(NIM_SETFOCUS, &data);
  }
  if (tray.open_menu) {
    tray.open_menu = false;
    if (tray.menu && tray.item_count && tray.icon_added) {
      POINT point = tray.menu_point;
      if (point.x != -1 || point.y != -1 || GetCursorPos(&point)) {
        SetForegroundWindow(tray.window);
        TrackPopupMenuEx(tray.menu, TPM_RIGHTBUTTON, point.x, point.y, tray.window, NULL);
      }
    }
  }
  deliver_notice();
}

void tray_shutdown(void) {
  if (!tray.window)
    return;
  accept_notices(false);
  NOTIFYICONDATAW data = {0};
  if (tray.icon_added)
    (void)shell_icon(NIM_DELETE, &data);
  if (tray.menu) {
    EndMenu();
    DestroyMenu(tray.menu);
  }
  DestroyWindow(tray.window);
  UnregisterClassW(TRAY_WINDOW_CLASS, tray.instance);
  memset(&tray, 0, sizeof(tray));
}
