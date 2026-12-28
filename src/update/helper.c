// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "helper.h"

#include "../platform/spawn.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

#include "../platform/update.h"

int cdm_update_helper_main(int argc, char **argv) {
  if (argc != 7 || strcmp(argv[1], "--setup") != 0)
    return 2;
  char *end = NULL;
  errno = 0;
  unsigned long pid = strtoul(argv[6], &end, 10);
  if (errno || end == argv[6] || *end || argv[6][0] == '-')
    return 2;
  errno = 0;
  unsigned long long size = strtoull(argv[4], &end, 10);
  if (errno || !size || end == argv[4] || *end || argv[4][0] == '-')
    return 2;
  return cdm_platform_update_run_setup(argv[2], argv[3], size, argv[5], pid);
}

#else

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CDM_HELPER_WAIT_SECONDS 120

static bool parse_long(const char *text, unsigned long *out) {
  if (!text || !text[0])
    return false;
  char *end = NULL;
  errno = 0;
  unsigned long value = strtoul(text, &end, 10);
  if (errno != 0 || !end || *end != '\0' || text[0] == '-')
    return false;
  *out = value;
  return true;
}

static bool wait_for_process(unsigned long pid) {
  if (pid <= 0)
    return true;
  struct timespec pause = {.tv_sec = 0, .tv_nsec = 100 * 1000 * 1000};
  for (int i = 0; i < CDM_HELPER_WAIT_SECONDS * 10; i++) {
    if (kill((pid_t)pid, 0) != 0 && errno == ESRCH)
      return true;
    nanosleep(&pause, NULL);
  }
  return false;
}

static void detach_stdio(void) {
  int null = open("/dev/null", O_RDWR | O_CLOEXEC);
  if (null < 0)
    return;
  (void)dup2(null, STDIN_FILENO);
  (void)dup2(null, STDOUT_FILENO);
  (void)dup2(null, STDERR_FILENO);
  if (null > STDERR_FILENO)
    (void)close(null);
}

static void clear_appimage_environment(const char *exe_path) {
  const char *image = getenv("APPIMAGE");
  const char *appdir = getenv("APPDIR");
  struct stat target, original;
  if (!image || !appdir || !appdir[0] || stat(exe_path, &target) != 0 ||
      stat(image, &original) != 0 || target.st_dev != original.st_dev ||
      target.st_ino != original.st_ino)
    return;
  char *directory = strdup(appdir);
  if (!directory)
    return;
  size_t length = strlen(directory);
  const char *const keys[] = {"PATH", "LD_LIBRARY_PATH", "XDG_DATA_DIRS",
                              "GIO_EXTRA_MODULES"};
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    const char *value = getenv(keys[i]);
    if (!value)
      continue;
    char *host = malloc(strlen(value) + 1);
    if (!host)
      continue;
    size_t used = 0;
    while (*value) {
      size_t entry = strcspn(value, ":");
      if (entry && !(entry >= length && strncmp(value, directory, length) == 0 &&
                     (entry == length || value[length] == '/'))) {
        if (used)
          host[used++] = ':';
        memcpy(host + used, value, entry);
        used += entry;
      }
      value += entry;
      if (*value)
        ++value;
    }
    host[used] = '\0';
    if (used)
      setenv(keys[i], host, 1);
    else
      unsetenv(keys[i]);
    free(host);
  }
  free(directory);
  unsetenv("APPDIR");
  unsetenv("APPIMAGE");
  unsetenv("OWD");
}

int cdm_update_helper_main(int argc, char **argv) {
  unsigned long wait_pid = 0;
  const char *exe_path = NULL;
  bool reopen = false;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--wait-pid") == 0 && i + 1 < argc) {
      if (!parse_long(argv[++i], &wait_pid))
        return 2;
    } else if (strcmp(argv[i], "--exec") == 0 && i + 1 < argc) {
      exe_path = argv[++i];
    } else if (strcmp(argv[i], "--reopen") == 0) {
      reopen = true;
    } else {
      fprintf(stderr,
              "Usage: cdm update-helper --wait-pid PID --exec PATH\n");
      return 2;
    }
  }
  if (!exe_path || !exe_path[0])
    return 2;

  if (!wait_for_process(wait_pid))
    return 1;
  clear_appimage_environment(exe_path);
  if (reopen) {
    if (spawn_daemon_detached(exe_path) != 0)
      return 1;
    char *const gui_argv[] = {(char *)exe_path, (char *)"gui", NULL};
    execv(exe_path, gui_argv);
    return 1;
  }
  char *const restart_argv[] = {(char *)exe_path, (char *)"daemon", NULL};
  execv(exe_path, restart_argv);
  return 1;
}

int cdm_update_spawn_restart(const char *exe_path, unsigned long wait_pid, bool reopen) {
  if (!exe_path || !exe_path[0])
    return -1;
  char self[1024];
  get_self_exe_path(self, sizeof(self));
  if (!self[0])
    return -1;

  char pid_text[32];
  snprintf(pid_text, sizeof(pid_text), "%lu", wait_pid);

  pid_t child = fork();
  if (child < 0)
    return -1;
  if (child == 0) {
    (void)setsid();
    detach_stdio();
    char *const arguments[] = {
        self,           (char *)"update-helper", (char *)"--wait-pid",
        pid_text,       (char *)"--exec",        (char *)exe_path,
        reopen ? (char *)"--reopen" : NULL, NULL};
    execv(self, arguments);
    _exit(1);
  }
  /* The helper is intentionally not waited for; it is reaped by init after
   * this process exits. */
  return 0;
}

#endif /* _WIN32 */
