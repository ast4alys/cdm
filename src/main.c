// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "platform/ipc_socket.h"
#include "platform/spawn.h"
#include "platform/daemon_autostart.h"
#include "platform/thread.h"
#include "cdm_version.h"
#include "native_host/browser_install.h"
#include "update/helper.h"
#include "utils/config.h"
#include "utils/log.h"

#if defined(_WIN32) && defined(CDM_WINDOWS_LIFECYCLE)
#include "platform/ffmpeg_setup_windows.h"
#include "platform/update_cli_windows.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* Forward declarations for the daemon and CLI entry points. */
int run_daemon(void);
int run_cli(int argc, char **argv);

static void print_version(void) {
  const char *commit = CDM_BUILD_COMMIT[0] ? CDM_BUILD_COMMIT : "unknown";
  const char *date = CDM_BUILD_DATE[0] ? CDM_BUILD_DATE : "unknown";
  printf("cdm %s (%s, %s, %s)\n", CDM_VERSION, commit, date, CDM_CHANNEL);
}

#ifdef _WIN32
static bool launch_rust_gui(void) {
  char candidate[4096];
  return spawn_find_gui(candidate, sizeof(candidate)) &&
         spawn_query_ipc_protocol(candidate, 1500) == IPC_PROTOCOL_VERSION &&
         spawn_gui_detached(candidate) == 0;
}
#else
/**
 * Replace this process with the Rust/GPUI frontend.
 *
 * Candidates are tried in order: $CDM_GUI_BINARY, a sibling of the current
 * executable, then `cdm-gui` on $PATH. Each candidate must answer the same
 * IPC protocol version as this binary, so a stale client from another install
 * cannot run against the current daemon. An explicit $CDM_GUI_BINARY is
 * authoritative: when it is set, no other location is tried.
 *
 * Returns only when no usable cdm-gui could be executed.
 */
static bool launch_rust_gui(void) {
  char *const gui_argv[] = {(char *)"cdm-gui", NULL};
  char candidate[1024] = {0};

  const char *override = getenv("CDM_GUI_BINARY");
  if (override && override[0] != '\0') {
    if (override[0] == '/' &&
        spawn_query_ipc_protocol(override, 1500) == IPC_PROTOCOL_VERSION)
      execv(override, gui_argv);
    return false;
  }

  char exe_path[1024] = {0};
  get_self_exe_path(exe_path, sizeof(exe_path));
  if (exe_path[0] != '\0') {
    char *slash = strrchr(exe_path, '/');
    if (slash) {
      size_t dir_len = (size_t)(slash - exe_path) + 1;
      if (dir_len + strlen("cdm-gui") < sizeof(candidate)) {
        memcpy(candidate, exe_path, dir_len);
        strcpy(candidate + dir_len, "cdm-gui");
        if (spawn_query_ipc_protocol(candidate, 1500) == IPC_PROTOCOL_VERSION)
          execv(candidate, gui_argv);
      }
    }
  }

  if (spawn_find_in_path("cdm-gui", candidate, sizeof(candidate)) &&
      spawn_query_ipc_protocol(candidate, 1500) == IPC_PROTOCOL_VERSION)
    execv(candidate, gui_argv);
  return false;
}
#endif

/** Report that a matching desktop client could not be found. */
static int gui_unavailable(void) {
#ifdef _WIN32
  fprintf(stderr, "cdm: could not launch a GUI speaking IPC protocol v%d. "
          "Install cdm-gui.exe next to cdm.exe or set CDM_GUI_BINARY to its absolute path.\n",
          IPC_PROTOCOL_VERSION);
#else
  const char *override = getenv("CDM_GUI_BINARY");
  if (override && override[0] != '\0') {
    fprintf(stderr,
            "cdm: $CDM_GUI_BINARY=%s does not speak IPC protocol v%d.\n",
            override, IPC_PROTOCOL_VERSION);
    return 1;
  }
  fprintf(stderr,
          "cdm: cdm-gui was not found or does not speak IPC protocol v%d.\n"
          "     Looked next to cdm and on PATH. Build it with "
          "`cmake -DDOWNLOADMGR_BUILD_RUST_GUI=ON`,\n"
          "     install a matching cdm-gui next to cdm, or set "
          "CDM_GUI_BINARY.\n",
          IPC_PROTOCOL_VERSION);
#endif
  return 1;
}
#ifdef CDM_WINDOWS_LIFECYCLE
static int lifecycle_unsupported(const char *command) {
  fprintf(stderr, "cdm: %s is unsupported in the Windows lifecycle build.\n",
          command);
  return 1;
}

/* Reject deferred CLI commands before config initialization or auto-start. */
static const char *deferred_command(int argc, char **argv) {
  if (argc < 2)
    return NULL;
  const char *command = argv[1];
  if (strcmp(command, "cli") == 0 && argc >= 3) {
    command = argv[2];
    if (strcmp(command, "browser") == 0)
      return command;
  }
  if (strcmp(command, "update-helper") == 0)
    return command;
  return NULL;
}
#endif

/**
 * Make sure the daemon is running.
 *
 * If it isn't, locate the current executable and spawn it as a detached
 * daemon.  Returns 0 if the daemon is (or becomes) ready, -1 on failure.
 */
static int ensure_daemon_running(void) {
  if (ipc_server_is_running())
    return 0;

  char exe_path[1024] = {0};
  get_self_exe_path(exe_path, sizeof(exe_path));
  if (exe_path[0] == '\0') {
    LOG_ERROR("Could not resolve executable path; cannot auto-start daemon");
    return -1;
  }

  LOG_INFO("Daemon not running, starting it...");
  if (spawn_daemon_detached(exe_path) != 0) {
    LOG_ERROR("Failed to start daemon");
    return -1;
  }

  /* Wait up to 5 seconds for the daemon socket to appear. */
  for (int i = 0; i < 50; i++) {
    if (ipc_server_is_running()) {
      LOG_INFO("Daemon is ready");
      return 0;
    }
    dm_thread_sleep_ms(100);
  }

  LOG_ERROR("Daemon did not become ready in time");
  return -1;
}

static int stop_daemon(void) {
  bool requested = false;
  for (int attempt = 0; attempt < 100; ++attempt) {
    if (!requested)
      requested = ipc_server_request_shutdown() == 0;
    IpcDaemonLock lock = IPC_INVALID_DAEMON_LOCK;
    int result = ipc_daemon_lock_acquire(&lock);
    if (result == 0) {
      ipc_daemon_lock_release(lock);
      if (!ipc_server_is_running())
        return 0;
    }
    if (result < 0)
      break;
    dm_thread_sleep_ms(100);
  }
  fputs("cdm daemon: could not confirm shutdown\n", stderr);
  return 1;
}

#ifdef _WIN32
static int run_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
#ifndef CDM_WINDOWS_LIFECYCLE
  /* Internal restart helper: wait for the old daemon, then exec the new one. */
  if (argc >= 2 && strcmp(argv[1], "update-helper") == 0)
    return cdm_update_helper_main(argc - 1, argv + 1);
#endif

  /* Version reporting is local and never needs config or a running daemon. */
  if ((argc == 2 && strcmp(argv[1], "--ipc-version") == 0) ||
      (argc == 3 && strcmp(argv[1], "cli") == 0 &&
       strcmp(argv[2], "--ipc-version") == 0)) {
    printf("%u\n", (unsigned)IPC_PROTOCOL_VERSION);
    return 0;
  }
  if (argc == 2 && (strcmp(argv[1], "--version") == 0 ||
                    strcmp(argv[1], "-V") == 0 ||
                    strcmp(argv[1], "version") == 0)) {
    print_version();
    return 0;
  }
  if (argc == 3 && strcmp(argv[1], "cli") == 0 &&
      (strcmp(argv[2], "--version") == 0 || strcmp(argv[2], "version") == 0)) {
    print_version();
    return 0;
  }

  if (argc >= 2 && strcmp(argv[1], "browser") == 0)
    return browser_install_main(argc - 1, argv + 1);

#ifdef CDM_WINDOWS_LIFECYCLE
  const char *unsupported = deferred_command(argc, argv);
  if (unsupported)
    return lifecycle_unsupported(unsupported);
#endif

  /* CLI diagnostics go to stderr; the daemon replaces this with a file. */
  LogConfig log_config = {.file = "", .stderr_copy = true};
  LogInitOptions log_options = {.role = "cli", .config = &log_config};
  (void)log_init(&log_options);

#if defined(_WIN32) && defined(CDM_WINDOWS_LIFECYCLE)
  if (argc == 2 && strcmp(argv[1], "--ffmpeg-consent") == 0)
    return ffmpeg_setup_prompt();
  if (argc >= 2 && strcmp(argv[1], "update") == 0)
    return cdm_windows_update_command(argc - 1, argv + 1);
#endif

  /* Lifecycle commands do not need configuration; run_daemon loads it. */
  if (argc >= 2 &&
      (strcmp(argv[1], "daemon") == 0 || strcmp(argv[1], "--daemon") == 0)) {
    if (argc == 2)
      return run_daemon();
    if (argc == 3 && strcmp(argv[2], "stop") == 0)
      return stop_daemon();
    if (argc == 3 && strcmp(argv[2], "restart") == 0)
      return stop_daemon() != 0 || ensure_daemon_running() != 0;
    if (argc == 3 && (strcmp(argv[2], "enable") == 0 ||
                      strcmp(argv[2], "disable") == 0 ||
                      strcmp(argv[2], "status") == 0))
      return daemon_autostart_command(argv[2]);
    fprintf(stderr, "Usage: cdm daemon [enable|disable|status|stop|restart]\n");
    return 2;
  }

  if (argc >= 2 && strcmp(argv[1], "log") == 0)
    return run_cli(argc, argv);

  if (argc >= 2 && strcmp(argv[1], "doctor") == 0)
    return run_cli(argc, argv);

  config_init(NULL);

  if (argc < 2 || strcmp(argv[1], "gui") == 0 || strcmp(argv[1], "ui") == 0) {
    if (ensure_daemon_running() != 0)
      return 1;
    return launch_rust_gui() ? 0 : gui_unavailable();
  }

  const char *mode = argv[1];
#ifndef CDM_WINDOWS_LIFECYCLE
  if (strcmp(mode, "update") == 0)
    return run_cli(argc, argv);

#endif

  if (strcmp(mode, "cli") == 0) {
    if (argc >= 3 && (strcmp(argv[2], "log") == 0 ||
                      strcmp(argv[2], "doctor") == 0))
      return run_cli(argc - 1, argv + 1);
    if (ensure_daemon_running() != 0)
      return 1;
    return run_cli(argc - 1, argv + 1);
  }

  if (strcmp(mode, "config") == 0) {
    /* `config path` is local; everything else needs the daemon. */
    if (argc >= 3 && strcmp(argv[2], "path") == 0)
      return run_cli(argc, argv);
    if (ensure_daemon_running() != 0)
      return 1;
    return run_cli(argc, argv);
  }

  /* User-friendly usage (not a log message). */
  fprintf(stderr, "Usage: %s [daemon [enable|disable|status|stop|restart]|gui|cli|config|log|doctor|browser|update|version]\n", argv[0]);
  fprintf(stderr, "  daemon  — Run in background or manage login autostart\n");
  fprintf(stderr, "  gui     — Open the Rust graphical client (default)\n");
  fprintf(stderr, "  cli     — Command-line interface\n");
  fprintf(stderr, "  config  — View or change daemon settings\n");
  fprintf(stderr, "  log     — Show log paths or tail the daemon log\n");
  fprintf(stderr, "  doctor  — Print diagnostics for support\n");
  fprintf(stderr, "  browser — Install or uninstall native messaging registration\n");
  fprintf(stderr, "  update  — Check status or a newer release\n");
  fprintf(stderr, "  version — Print the product version (also --version)\n");
  return 1;
}

#ifdef _WIN32
int wmain(int argc, wchar_t **wide_argv) {
  char **argv = calloc((size_t)argc + 1, sizeof(*argv));
  if (!argv)
    return 1;
  int converted = 0;
  while (converted < argc) {
    const wchar_t *arg = wide_argv[converted];
    int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arg, -1,
                                     NULL, 0, NULL, NULL);
    if (!length)
      break;
    argv[converted] = malloc((size_t)length);
    if (!argv[converted] ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arg, -1,
                             argv[converted], length, NULL, NULL))
      break;
    ++converted;
  }
  int result = 1;
  if (converted == argc)
    result = run_main(argc, argv);
  else
    fputs("cdm: could not convert command line to UTF-8\n", stderr);
  for (int i = 0; i < argc; ++i)
    free(argv[i]);
  free(argv);
  return result;
}
#endif
