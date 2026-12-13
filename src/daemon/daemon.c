// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "daemon.h"

#include "../core/queue_manager.h"
#include "../core/scheduler.h"
#include "../persistence/db.h"
#include "../platform/bandwidth.h"
#include "../platform/file_io.h"
#include "../platform/ipc_socket.h"
#include "../platform/install_source.h"
#include "../platform/paths.h"
#include "../platform/thread.h"
#include "../platform/spawn.h"
#include "../platform/tray.h"
#include "../update/service.h"
#include "../utils/config.h"
#include "../utils/log.h"
#include "../utils/notify.h"

#include "cdm_version.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>
#endif

/* Internal helpers */

static volatile sig_atomic_t g_shutdown_requested = 0;
static bool g_data_dir_migrated = false;
static bool g_daemon_log_migrated = false;
static char g_daemon_log_path[1024] = {0};
static char g_old_daemon_log_path[1024] = {0};
#ifndef CDM_WINDOWS_LIFECYCLE
/* Tray callbacks run on a separate GLib thread; the daemon loop owns actions. */
enum { TRAY_NONE, TRAY_PAUSE_ALL, TRAY_RESUME_ALL, TRAY_QUIT };
static _Atomic int g_tray_request = TRAY_NONE;

/* Update checks are daemon-owned and run on a separate, low-priority thread so
 * a slow feed never blocks scheduler_tick(). */
static _Atomic bool g_update_stop = false;
static dm_thread_t g_update_thread;
static bool g_update_thread_started = false;

static void broadcast_update(const CdmUpdateResult *result, const char *json) {
  if (!result->available || !result->notify)
    return;
  if (json)
    ipc_broadcast_update_available(json);
  char title[128];
  snprintf(title, sizeof(title), "cdm %s is available", result->latest_version);
  char body[512];
  if (result->managed)
    snprintf(body, sizeof(body),
             "You are running %s. Update with: %s", result->current_version,
             cdm_install_source_update_command(result->install_source));
  else
    snprintf(body, sizeof(body),
             "You are running %s. Open cdm to review the release.",
             result->current_version);
  dm_notify_send(title, body, DM_NOTIFY_INFO);
}

static int update_periodic_thread(void *arg) {
  (void)arg;
  CdmInstallSource source = cdm_install_source_detect();
  /* Source checkouts and unknown installs update through git/manual means.
   * Skipping the background feed also keeps the test suite fully offline. */
  bool auto_check = source != CDM_INSTALL_SOURCE_SOURCE &&
                    source != CDM_INSTALL_SOURCE_UNKNOWN;
  if (!auto_check)
    LOG_DEBUG("Automatic update checks are disabled for the %s install",
              cdm_install_source_name(source));
  while (!atomic_load(&g_update_stop)) {
    if (auto_check) {
      DownloadManagerConfig config;
      config_get(&config);
      CdmUpdateResult result;
      if (cdm_update_check_run(&config, CDM_VERSION, false, &result)) {
        char *json = cdm_update_result_json(&result);
        broadcast_update(&result, json);
        cdm_update_result_json_free(json);
      } else if (result.error[0]) {
        LOG_DEBUG("Update check failed: %s", result.error);
      }
    }
    for (int i = 0; i < 150 && !atomic_load(&g_update_stop); i++)
      dm_thread_sleep_ms(200); /* 30 s between policy evaluations */
  }
  return 0;
}

static void start_update_thread(void) {
  atomic_store(&g_update_stop, false);
  if (dm_thread_create(&g_update_thread, update_periodic_thread, NULL) == 0)
    g_update_thread_started = true;
  else
    LOG_WARN("Could not start the update check thread");
}

static void stop_update_thread(void) {
  if (!g_update_thread_started)
    return;
  atomic_store(&g_update_stop, true);
  (void)dm_thread_join(&g_update_thread, NULL);
  g_update_thread_started = false;
}

static void request_tray_action(void *user_data) {
  atomic_store(&g_tray_request, (int)(intptr_t)user_data);
}

typedef struct {
  uint32_t ids[128];
  size_t count;
} TrayDownloadPage;

static int collect_tray_download(const DbDownloadRow *row, void *ctx) {
  TrayDownloadPage *page = ctx;
  page->ids[page->count++] = row->id;
  return 0;
}

static void apply_tray_bulk_action(bool pause_all) {
  uint32_t offset = 0;
  for (;;) {
    TrayDownloadPage page = {0};
    int count = db_visit_downloads_page(collect_tray_download, &page,
                                        offset, 128);
    if (count < 0) {
      LOG_ERROR("Could not list downloads for tray action");
      return;
    }
    for (size_t i = 0; i < page.count; i++) {
      uint32_t id = page.ids[i];
      DownloadStatus status;
      if (!queue_manager_get_status(id, &status))
        continue;
      if (pause_all && (status == DOWNLOAD_ACTIVE || status == DOWNLOAD_QUEUED)) {
        bool was_active = queue_manager_pause(id);
        if (!was_active) {
          db_update_status(id, "PAUSED");
          ipc_broadcast_status(id, "Paused", 0.0f);
        }
      } else if (!pause_all && (status == DOWNLOAD_PAUSED || status == DOWNLOAD_ERROR)) {
        if (queue_manager_resume(id)) {
          db_update_status(id, "QUEUED");
          ipc_broadcast_status(id, "QUEUED", 0.0f);
        }
      }
    }
    if (count < 128 || offset > UINT32_MAX - 128)
      return;
    offset += 128;
  }
}

#endif
static void request_shutdown(int sig) {
  (void)sig;
  g_shutdown_requested = 1;
}

#ifdef _WIN32
static bool prepare_state_dirs(void) {
  const struct {
    CdmPathKind kind;
    const char *name;
  } directories[] = {
      {CDM_PATH_STATE, "state"}, {CDM_PATH_CONFIG, "config"},
      {CDM_PATH_DATA, "data"}, {CDM_PATH_CACHE, "cache"},
  };
  for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i) {
    char path[1024];
    cdm_path_dir(directories[i].kind, path, sizeof(path));
    if (cdm_path_create(path) != 0) {
      fprintf(stderr, "cdm daemon: could not prepare %s directory: %s\n",
              directories[i].name, path[0] ? path : "(unresolved path)");
      return false;
    }
  }
  return true;
}
#else

/**
 * Return the daemon's data directory (normally ~/.local/share/cdm, or the
 * XDG/portable/CDM_DATA_HOME equivalent), creating it on first call.
 */
static const char *get_data_dir(void) {
  static char path[1024] = {0};
  if (path[0] == '\0') {
    cdm_path_dir(CDM_PATH_DATA, path, sizeof(path));
    const char *home = getenv("HOME");
    if (home && path[0]) {
      char old_path[1024];
      snprintf(old_path, sizeof(old_path), "%s/.local/share/downloadmgr", home);
      if (access(old_path, F_OK) == 0 && access(path, F_OK) != 0) {
        char parent[1024];
        snprintf(parent, sizeof(parent), "%s/.local/share", home);
        if (file_ensure_directory(parent) == 0 && rename(old_path, path) == 0)
          g_data_dir_migrated = true;
      }
    }
    (void)file_ensure_directory(path);
  }
  return path;
}

/**
 * Daemonise the process (double‑fork, new session, redirect
 * stdin/stdout/stderr to /dev/null).
 */
static void daemonize(void) {
  pid_t pid = fork();
  if (pid < 0)
    exit(1);
  if (pid > 0)
    exit(0); /* parent exits */

  setsid();

  pid = fork();
  if (pid < 0)
    exit(1);
  if (pid > 0)
    exit(0); /* first child exits */

  int devnull = open("/dev/null", O_RDWR);
  if (devnull >= 0) {
    dup2(devnull, STDIN_FILENO);
    dup2(devnull, STDOUT_FILENO);
    dup2(devnull, STDERR_FILENO);
    if (devnull > 2)
      close(devnull);
  }
}

/** Copy a file, preserving owner-only permissions on the destination. */
static bool copy_log_file(const char *source, const char *destination) {
  FILE *input = fopen(source, "rb");
  if (!input)
    return false;
  int fd = open(destination, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    fclose(input);
    return false;
  }
  (void)fchmod(fd, 0600);
  FILE *output = fdopen(fd, "wb");
  if (!output) {
    int saved = errno;
    close(fd);
    fclose(input);
    errno = saved;
    return false;
  }

  char buffer[8192];
  bool ok = true;
  size_t count;
  while ((count = fread(buffer, 1, sizeof(buffer), input)) > 0) {
    if (fwrite(buffer, 1, count, output) != count) {
      ok = false;
      break;
    }
  }
  if (ferror(input))
    ok = false;
  if (fclose(input) != 0)
    ok = false;
  if (fclose(output) != 0)
    ok = false;
  if (!ok)
    unlink(destination);
  return ok;
}

/**
 * Move the pre-state-directory daemon log once.
 *
 * Returns true when the old file was moved or copied. The caller logs the
 * move after the new file sink is open.
 */
static bool migrate_daemon_log(const char *new_path) {
  if (getenv("CDM_LOG_FILE"))
    return false;
  char old_path[1024];
  cdm_path_data_file("daemon.log", old_path, sizeof(old_path));
  if (strcmp(old_path, new_path) == 0)
    return false;
  if (access(new_path, F_OK) == 0 || access(old_path, F_OK) != 0)
    return false;

  char parent[1024];
  snprintf(parent, sizeof(parent), "%s", new_path);
  char *slash = strrchr(parent, '/');
  if (slash) {
    *slash = '\0';
    (void)file_ensure_directory(parent);
  }

  if (rename(old_path, new_path) == 0)
    return true;
  if (!copy_log_file(old_path, new_path))
    return false;
  unlink(old_path);
  return true;
}
#endif

/** Stage 1: console-only bootstrap before any configuration is loaded. */
static void init_logging_bootstrap(void) {
  LogConfig config = {.file = "", .stderr_copy = true};
  LogInitOptions options = {.role = "daemon", .config = &config};
  (void)log_init(&options);
}

/**
 * Stage 2: open the role file before daemonize() redirects stderr, so early
 * startup failures reach disk. Configuration is applied later.
 */
static void init_daemon_logging(void) {
  log_default_path("daemon", g_daemon_log_path, sizeof(g_daemon_log_path));
#ifndef _WIN32
  g_daemon_log_migrated = migrate_daemon_log(g_daemon_log_path);
  if (g_daemon_log_migrated)
    cdm_path_data_file("daemon.log", g_old_daemon_log_path,
                       sizeof(g_old_daemon_log_path));
#endif

  bool stderr_copy = file_stdin_is_terminal() || getenv("CDM_FOREGROUND") != NULL;
  LogConfig config = {.stderr_copy = stderr_copy};
  LogInitOptions options = {.role = "daemon", .config = &config};
  (void)log_init(&options);
}

/* Public API */

int run_daemon(void) {
  init_logging_bootstrap();
  IpcDaemonLock lock_fd = IPC_INVALID_DAEMON_LOCK;
  int lock_result = ipc_daemon_lock_acquire(&lock_fd);
  if (lock_result == 1) {
    IpcProcessId existing_pid = 0;
    int probe = ipc_server_get_pid(&existing_pid);
    LOG_DEBUG("Daemon lock is held; IPC probe result=%d", probe);
    if (probe == 1)
      fprintf(stderr, "cdm daemon: already running (pid %lu)\n",
              (unsigned long)existing_pid);
    else if (probe == 0)
      fprintf(stderr, "cdm daemon: already starting\n");
    else
      fprintf(stderr, "cdm daemon: another daemon holds the lock; "
                      "could not determine its PID: %s\n", strerror(errno));
    return 1;
  }
  if (lock_result != 0) {
    LOG_DEBUG("Could not acquire the daemon lock");
    fprintf(stderr, "cdm daemon: could not acquire daemon lock\n");
    return 1;
  }

  IpcProcessId existing_pid = 0;
  int probe = ipc_server_get_pid(&existing_pid);
  if (probe == 1) {
    fprintf(stderr, "cdm daemon: already running (pid %lu)\n",
            (unsigned long)existing_pid);
    ipc_daemon_lock_release(lock_fd);
    return 1;
  }
  if (probe < 0) {
    LOG_DEBUG("Could not inspect the IPC listener: %s", strerror(errno));
    fprintf(stderr, "cdm daemon: could not inspect IPC listener: %s\n",
            strerror(errno));
    ipc_daemon_lock_release(lock_fd);
    return 1;
  }

#ifdef _WIN32
  if (!prepare_state_dirs()) {
    log_close();
    ipc_daemon_lock_release(lock_fd);
    return 1;
  }
#else
  /* Resolve/migrate the data directory first so the old daemon.log, if any,
     is visible to the log migration below. */
  (void)get_data_dir();
#endif

  /* Open the role log file before daemonize() redirects stderr. */
  init_daemon_logging();

  /* Daemonise if stdin is not a terminal. Service managers that supervise a
     foreground process set CDM_FOREGROUND=1 and keep the PID they launched. */
#ifndef _WIN32
  if (!file_stdin_is_terminal() && !getenv("CDM_FOREGROUND"))
    daemonize();
#endif

  config_init(NULL);
#ifndef CDM_WINDOWS_LIFECYCLE
  spawn_media_tools_init();
#endif

  if (g_daemon_log_migrated)
    LOG_INFO("Migrated daemon log from %s to %s", g_old_daemon_log_path,
             g_daemon_log_path);
  if (g_data_dir_migrated)
    LOG_INFO("Migrated data directory from ~/.local/share/downloadmgr to "
             "~/.local/share/cdm");

  /* Guard against multiple instances. */
  if (ipc_server_is_running()) {
    LOG_ERROR("Daemon is already running");
    ipc_daemon_lock_release(lock_fd);
    return 1;
  }

  /* Open (or create) the database. */
  char db_path[1024];
  cdm_path_data_file("downloads.db", db_path, sizeof(db_path));
  if (db_init(db_path) != 0) {
#ifdef _WIN32
    if (!file_stdin_is_terminal() && !getenv("CDM_FOREGROUND"))
      fprintf(stderr, "cdm daemon: Failed to initialize database at %s\n", db_path);
#endif
    LOG_ERROR("Failed to initialize database at %s", db_path);
    log_close();
    ipc_daemon_lock_release(lock_fd);
    return 1;
  }

  curl_global_init(CURL_GLOBAL_DEFAULT);
#ifndef CDM_WINDOWS_LIFECYCLE
  dm_notify_init();
#endif

  /* Restore any downloads that were in progress before a crash. */
  db_restore_queue();
  queue_manager_seed_next_id(db_get_max_id() + 1);

  if (ipc_server_start() != 0) {
    LOG_ERROR("Failed to start IPC server");
    curl_global_cleanup();
    db_close();
    ipc_daemon_lock_release(lock_fd);
    return 1;
  }
#ifndef CDM_WINDOWS_LIFECYCLE
  start_update_thread();
#endif

  signal(SIGINT, request_shutdown);
  signal(SIGTERM, request_shutdown);
#ifndef _WIN32
  signal(SIGPIPE, SIG_IGN);
#endif

  const char *active_log = getenv("CDM_LOG_FILE");
  if (!active_log || !active_log[0])
    active_log = g_daemon_log_path;
  LOG_INFO("Daemon started, listening on socket, logging to %s", active_log);

  /* Main event loop (tick ≈ 200 ms). */
  int iteration = 0;
#ifndef CDM_WINDOWS_LIFECYCLE
  bool tray_started = false;
#endif
  while (!g_shutdown_requested && !ipc_daemon_shutdown_requested()) {
#ifndef CDM_WINDOWS_LIFECYCLE
    if (iteration == 0 && tray_init("folder-download") == 0) {
      const TrayMenuItem items[] = {
          {"Pause all", true, request_tray_action, (void *)(intptr_t)TRAY_PAUSE_ALL},
          {"Resume all", true, request_tray_action, (void *)(intptr_t)TRAY_RESUME_ALL},
          {"Quit", true, request_tray_action, (void *)(intptr_t)TRAY_QUIT},
      };
      tray_set_menu(items, sizeof(items) / sizeof(items[0]));
      tray_started = true;
    }
    int action = atomic_exchange(&g_tray_request, TRAY_NONE);
    if (action == TRAY_QUIT) {
      g_shutdown_requested = 1;
      break;
    }
    if (action == TRAY_PAUSE_ALL || action == TRAY_RESUME_ALL)
      apply_tray_bulk_action(action == TRAY_PAUSE_ALL);
#endif
    if (iteration % 25 == 0) /* roughly every 5 seconds */
      LOG_DEBUG("Daemon heartbeat: iter %d", iteration);
    iteration++;

    int64_t next_tick = dm_monotonic_ms() + 200;
#ifndef CDM_WINDOWS_LIFECYCLE
    scheduler_tick();
    scheduler_report_progress();
    bandwidth_tick();
#endif
    int64_t remaining = next_tick - dm_monotonic_ms();
    do {
      ipc_server_poll(remaining > 0 ? (int)remaining : 0);
      remaining = next_tick - dm_monotonic_ms();
    } while (remaining > 0 && !g_shutdown_requested &&
             !ipc_daemon_shutdown_requested());
  }

  LOG_INFO("Received shutdown signal, cleaning up");
#ifndef CDM_WINDOWS_LIFECYCLE
  if (tray_started)
    tray_shutdown();
  stop_update_thread();
#endif
  ipc_server_stop();
#ifndef CDM_WINDOWS_LIFECYCLE
  scheduler_shutdown();
#else
  queue_manager_clear_browser_contexts();
#endif
  db_close();
  curl_global_cleanup();
#ifndef CDM_WINDOWS_LIFECYCLE
  dm_notify_shutdown();
#endif
  log_close();
  ipc_daemon_lock_release(lock_fd);
  return 0;
}
