// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

/*
 * POSIX versioned-directory update primitives.
 *
 * Shared by Linux and macOS for portable/tarball installs. macOS also builds
 * update_macos.c for `.app` bundle swapping; Windows builds update_windows.c
 * instead of this file.
 */

#include "update.h"

#include "paths.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CDM_UPDATE_LINK_RETRIES 8

static void set_error(char *error, size_t error_size, const char *message) {
  if (error && error_size)
    snprintf(error, error_size, "%s", message);
}

static bool version_safe(const char *version) {
  if (!version || !version[0] || strlen(version) > 64)
    return false;
  for (const char *p = version; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
          (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '+' ||
          c == '_'))
      return false;
  }
  return strcmp(version, ".") != 0 && strcmp(version, "..") != 0;
}

static bool directory_exists(const char *path) {
  struct stat info;
  return lstat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static bool regular_file_exists(const char *path) {
  struct stat info;
  return lstat(path, &info) == 0 && S_ISREG(info.st_mode);
}

static bool fsync_directory(const char *path) {
  int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0)
    return false;
  bool ok = fsync(fd) == 0;
  close(fd);
  return ok;
}

static bool write_atomic_text(const char *path, const char *text,
                              char *error, size_t error_size) {
  char temporary[1200];
  int written = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", path);
  if (written < 0 || (size_t)written >= sizeof(temporary)) {
    set_error(error, error_size, "rollback marker path is too long");
    return false;
  }
  int fd = mkstemp(temporary);
  if (fd < 0) {
    set_error(error, error_size, "could not create the rollback marker");
    return false;
  }
  bool ok = fchmod(fd, S_IRUSR | S_IWUSR) == 0;
  size_t length = strlen(text);
  size_t used = 0;
  while (ok && used < length) {
    ssize_t wrote = write(fd, text + used, length - used);
    if (wrote < 0 && errno == EINTR)
      continue;
    if (wrote <= 0)
      ok = false;
    else
      used += (size_t)wrote;
  }
  if (ok)
    ok = fsync(fd) == 0;
  if (close(fd) != 0)
    ok = false;
  if (ok)
    ok = rename(temporary, path) == 0;
  if (!ok) {
    unlink(temporary);
    set_error(error, error_size, "could not record the previous version");
  }
  return ok;
}

/** Extract the version component from a `versions/<version>` or absolute path. */
static void version_from_link(const char *link, char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  out[0] = '\0';
  if (!link || !link[0])
    return;
  const char *base = strrchr(link, '/');
  base = base ? base + 1 : link;
  size_t length = strlen(base);
  if (length >= out_size)
    length = out_size - 1;
  memcpy(out, base, length);
  out[length] = '\0';
}

static bool read_current(const char *root, char *out, size_t out_size) {
  if (out && out_size)
    out[0] = '\0';
  char link_path[1200];
  if (snprintf(link_path, sizeof(link_path), "%s/current", root) >=
      (int)sizeof(link_path))
    return false;
  struct stat info;
  if (lstat(link_path, &info) != 0)
    return false;
  if (!S_ISLNK(info.st_mode))
    return false;
  char target[1024];
  ssize_t length = readlink(link_path, target, sizeof(target) - 1);
  if (length <= 0)
    return false;
  target[length] = '\0';
  version_from_link(target, out, out_size);
  return out && out[0];
}

bool cdm_platform_update_activate(const char *root, const char *version,
                                  char *previous, size_t previous_size,
                                  char *error, size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (previous && previous_size)
    previous[0] = '\0';
  if (!root || !root[0] || !version_safe(version)) {
    set_error(error, error_size, "invalid install root or version");
    return false;
  }

  char versions[1200];
  char target_dir[1400];
  char target_binary[1600];
  if (snprintf(versions, sizeof(versions), "%s/versions", root) >=
          (int)sizeof(versions) ||
      snprintf(target_dir, sizeof(target_dir), "%s/%s", versions, version) >=
          (int)sizeof(target_dir) ||
      snprintf(target_binary, sizeof(target_binary), "%s/bin/cdm", target_dir) >=
          (int)sizeof(target_binary)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }
  if (!directory_exists(root) || !directory_exists(versions)) {
    set_error(error, error_size, "the install root has no versions directory");
    return false;
  }
  if (!regular_file_exists(target_binary)) {
    set_error(error, error_size, "the staged version has no bin/cdm");
    return false;
  }

  char current_path[1200];
  if (snprintf(current_path, sizeof(current_path), "%s/current", root) >=
      (int)sizeof(current_path)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }
  struct stat current_info;
  if (lstat(current_path, &current_info) == 0 &&
      !S_ISLNK(current_info.st_mode)) {
    set_error(error, error_size, "the install's current entry is not a symlink");
    return false;
  }

  char old_version[80];
  read_current(root, old_version, sizeof(old_version));
  if (previous && previous_size)
    snprintf(previous, previous_size, "%s", old_version);

  char marker[1200];
  if (snprintf(marker, sizeof(marker), "%s/.previous", root) >=
      (int)sizeof(marker)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }

  /* Record the rollback target before the swap. If the swap then fails, the
   * marker still names the currently active version, which is a no-op
   * rollback rather than a dangling pointer. */
  if (old_version[0]) {
    if (!write_atomic_text(marker, old_version, error, error_size))
      return false;
  } else {
    (void)unlink(marker);
  }

  char link_target[1200];
  if (snprintf(link_target, sizeof(link_target), "versions/%s", version) >=
      (int)sizeof(link_target)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }

  char temporary[1400];
  char current[1200];
  if (snprintf(current, sizeof(current), "%s/current", root) >=
      (int)sizeof(current)) {
    set_error(error, error_size, "install path is too long");
    return false;
  }

  bool swapped = false;
  for (int attempt = 0; attempt < CDM_UPDATE_LINK_RETRIES; attempt++) {
    if (snprintf(temporary, sizeof(temporary), "%s/.current.%ld.%d", root,
                 (long)getpid(), attempt) >= (int)sizeof(temporary)) {
      set_error(error, error_size, "install path is too long");
      return false;
    }
    if (symlink(link_target, temporary) != 0) {
      if (errno == EEXIST)
        continue;
      set_error(error, error_size, "could not create the version symlink");
      return false;
    }
    if (rename(temporary, current) == 0) {
      swapped = true;
      break;
    }
    int saved = errno;
    unlink(temporary);
    if (saved != EEXIST && saved != ENOTEMPTY) {
      set_error(error, error_size, "could not activate the new version");
      return false;
    }
  }
  if (!swapped) {
    set_error(error, error_size, "could not activate the new version");
    return false;
  }

  (void)fsync_directory(root);
  return true;
}

bool cdm_platform_update_previous(const char *root, char *out,
                                  size_t out_size) {
  if (!out || out_size == 0)
    return false;
  out[0] = '\0';
  if (!root || !root[0])
    return false;
  char marker[1200];
  if (snprintf(marker, sizeof(marker), "%s/.previous", root) >=
      (int)sizeof(marker))
    return false;
  FILE *file = fopen(marker, "rb");
  if (!file)
    return false;
  char buffer[80];
  size_t got = fread(buffer, 1, sizeof(buffer) - 1, file);
  fclose(file);
  buffer[got] = '\0';
  while (got > 0 && (buffer[got - 1] == '\n' || buffer[got - 1] == '\r' ||
                     buffer[got - 1] == ' '))
    buffer[--got] = '\0';
  if (!version_safe(buffer))
    return false;
  snprintf(out, out_size, "%s", buffer);
  return true;
}

bool cdm_platform_update_replace_file(const char *target, const char *new_file,
                                      const char *backup, char *error,
                                      size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!target || !new_file || !backup || !target[0] || !new_file[0] ||
      !backup[0]) {
    set_error(error, error_size, "invalid update paths");
    return false;
  }
  struct stat target_info;
  if (lstat(target, &target_info) != 0 || !S_ISREG(target_info.st_mode)) {
    set_error(error, error_size, "the installed AppImage is not a regular file");
    return false;
  }
  char temporary[4096], previous[4096];
  if (snprintf(temporary, sizeof(temporary), "%s.update.XXXXXX", target) >=
          (int)sizeof(temporary) ||
      snprintf(previous, sizeof(previous), "%s.previous", temporary) >=
          (int)sizeof(previous)) {
    set_error(error, error_size, "the AppImage path is too long");
    return false;
  }

  /* Stage beside the target so activation remains atomic across filesystems. */
  int output = mkstemp(temporary);
  if (output < 0) {
    set_error(error, error_size, "could not create an update beside the AppImage");
    return false;
  }
  FILE *input = fopen(new_file, "rb");
  FILE *file = fdopen(output, "wb");
  bool ok = input && file;
  if (ok) {
    unsigned char bytes[65536];
    size_t size;
    while (ok && (size = fread(bytes, 1, sizeof(bytes), input)) != 0)
      ok = fwrite(bytes, 1, size, file) == size;
    ok = ok && !ferror(input) && fflush(file) == 0 &&
         fchmod(output, target_info.st_mode & 0777) == 0 && fsync(output) == 0;
  }
  if (input)
    fclose(input);
  if (file)
    ok = fclose(file) == 0 && ok;
  else
    close(output);

  if (ok)
    ok = link(target, previous) == 0 && rename(previous, backup) == 0 &&
         rename(temporary, target) == 0;
  if (!ok) {
    (void)unlink(previous);
    (void)unlink(temporary);
    set_error(error, error_size, "could not publish the updated AppImage");
    return false;
  }

  char directory[1024];
  snprintf(directory, sizeof(directory), "%s", target);
  char *slash = strrchr(directory, '/');
  if (slash) {
    if (slash == directory)
      slash[1] = '\0';
    else
      *slash = '\0';
    (void)fsync_directory(directory);
  }
  return true;
}

bool cdm_platform_update_restore_file(const char *target, const char *backup,
                                      char *error, size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!target || !backup || !target[0] || !backup[0]) {
    set_error(error, error_size, "invalid rollback paths");
    return false;
  }
  if (!regular_file_exists(backup)) {
    set_error(error, error_size, "no previous binary is available");
    return false;
  }
  if (rename(backup, target) != 0) {
    set_error(error, error_size, "could not restore the previous binary");
    return false;
  }
  return true;
}
