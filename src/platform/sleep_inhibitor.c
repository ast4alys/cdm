// SPDX-License-Identifier: MIT
#include "sleep_inhibitor.h"
#include "../utils/log.h"
#include <time.h>

#ifdef _WIN32
#include <windows.h>
static bool change_inhibitor(SleepInhibitor *state, bool acquire) {
  if (!acquire) {
    HANDLE request = (HANDLE)state->handle;
    PowerClearRequest(request, PowerRequestSystemRequired);
    CloseHandle(request);
    state->handle = 0;
    return true;
  }
  REASON_CONTEXT reason = {.Version = POWER_REQUEST_CONTEXT_VERSION,
                           .Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING};
  reason.Reason.SimpleReasonString = L"cdm queue is downloading";
  HANDLE request = PowerCreateRequest(&reason);
  if (request == INVALID_HANDLE_VALUE)
    return false;
  if (!PowerSetRequest(request, PowerRequestSystemRequired)) {
    CloseHandle(request);
    return false;
  }
  state->handle = (uintptr_t)request;
  return true;
}
#elif defined(__linux__)
#include <gio/gio.h>
#include <unistd.h>
static bool change_inhibitor(SleepInhibitor *state, bool acquire) {
  if (!acquire) {
    close((int)(state->handle - 1));
    state->handle = 0;
    return true;
  }
  GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
  if (!bus)
    return false;
  GUnixFDList *fds = NULL;
  GVariant *reply = g_dbus_connection_call_with_unix_fd_list_sync(
      bus, "org.freedesktop.login1", "/org/freedesktop/login1",
      "org.freedesktop.login1.Manager", "Inhibit",
      g_variant_new("(ssss)", "sleep", "cdm", "Queue is downloading", "block"),
      G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, &fds, NULL,
      NULL);
  if (reply) {
    gint handle;
    g_variant_get(reply, "(h)", &handle);
    int fd = fds ? g_unix_fd_list_get(fds, handle, NULL) : -1;
    if (fd >= 0)
      state->handle = (uintptr_t)fd + 1;
    g_variant_unref(reply);
  }
  g_clear_object(&fds);
  g_object_unref(bus);
  return state->handle != 0;
}
#else
static bool change_inhibitor(SleepInhibitor *state, bool acquire) {
  (void)state;
  return !acquire;
}
#endif

void sleep_inhibitor_set(SleepInhibitor *state, bool active) {
  if (!active)
    state->retry = 0;
  if (active == (state->handle != 0) || (active && time(NULL) < state->retry))
    return;
  if (change_inhibitor(state, active)) {
    state->retry = 0;
  } else {
    LOG_WARN("Could not change system sleep inhibitor");
    state->retry = time(NULL) + 60;
  }
}
