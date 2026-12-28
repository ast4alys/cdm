// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "apply.h"

#include "../platform/paths.h"
#include "../platform/file_io.h"
#include "../platform/sha256.h"
#include "../platform/spawn.h"
#include "../platform/update.h"
#include "version.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define CDM_TAR_BLOCK 512
#define CDM_TAR_MAX_ENTRIES 8192
#define CDM_TAR_MAX_PATH 1024
#define CDM_TAR_MAX_TOTAL_BYTES (1024ULL * 1024ULL * 1024ULL)
#define CDM_TAR_COPY_BUFFER 65536

static void set_error(char *error, size_t error_size, const char *message) {
  if (error && error_size)
    snprintf(error, error_size, "%s", message);
}

bool cdm_update_apply_allowed(CdmInstallSource source, char *error,
                              size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (cdm_install_source_is_managed(source)) {
    const char *command = cdm_install_source_update_command(source);
    if (error && error_size) {
      snprintf(error, error_size,
               "cdm is installed by %s; update through its channel instead"
               " (%s)",
               cdm_install_source_name(source),
               command[0] ? command : "the owning installer");
    }
    return false;
  }
#ifdef _WIN32
  if (source == CDM_INSTALL_SOURCE_MSI)
    return true;
#else
  if (source == CDM_INSTALL_SOURCE_PORTABLE ||
      source == CDM_INSTALL_SOURCE_APPIMAGE ||
      source == CDM_INSTALL_SOURCE_APP_BUNDLE)
    return true;
#endif
  if (source == CDM_INSTALL_SOURCE_SOURCE) {
    set_error(error, error_size,
              "this is a source build; update with "
              "`git pull && cmake --build build`");
    return false;
  }
  set_error(error, error_size,
            "the install source is unknown; reinstall from a release asset");
  return false;
}

/* SHA-256 ---------------------------------------------------------------- */

bool cdm_update_sha256_file(const char *path,
                            char digest[CDM_UPDATE_SHA256_HEX_SIZE],
                            unsigned long long *size, char *error,
                            size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (digest)
    digest[0] = '\0';
  if (size)
    *size = 0;
  if (!path || !path[0] || !digest) {
    set_error(error, error_size, "missing download path");
    return false;
  }

#ifdef _WIN32
  FILE *file = file_fopen(path, "rb");
#else
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  struct stat info;
  FILE *file = fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode)
                   ? fdopen(fd, "rb")
                   : NULL;
  if (!file && fd >= 0)
    close(fd);
#endif
  if (!file) {
    set_error(error, error_size, "could not open the downloaded asset");
    return false;
  }

  SHA256_CTX context;
  sha256_init(&context);
  unsigned char buffer[CDM_TAR_COPY_BUFFER];
  unsigned long long total = 0;
  size_t got;
  while ((got = fread(buffer, 1, sizeof(buffer), file)) != 0) {
    sha256_update(&context, buffer, got);
    total += got;
  }
  bool ok = !ferror(file);
  fclose(file);
  if (!ok) {
    set_error(error, error_size, "could not read the downloaded asset");
    return false;
  }

  unsigned char raw[SHA256_BLOCK_SIZE];
  sha256_final(&context, raw);
  sha256_to_hex(raw, digest);
  if (size)
    *size = total;
  return true;
}

static bool sha256_matches(const char *actual, const char *expected) {
  if (!actual || !expected || strlen(actual) != 64 || strlen(expected) != 64)
    return false;
  for (size_t i = 0; i < 64; i++) {
    if (tolower((unsigned char)actual[i]) !=
        tolower((unsigned char)expected[i]))
      return false;
  }
  return true;
}

bool cdm_update_verify_file(const char *path, unsigned long long expected_size,
                            const char *expected_sha256, const char *signature,
                            char *error, size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (expected_size == 0) {
    set_error(error, error_size, "the manifest declares no asset size");
    return false;
  }
  if (!expected_sha256 || strlen(expected_sha256) != 64) {
    set_error(error, error_size, "the manifest declares no SHA-256 digest");
    return false;
  }

  char digest[CDM_UPDATE_SHA256_HEX_SIZE];
  unsigned long long size = 0;
  if (!cdm_update_sha256_file(path, digest, &size, error, error_size))
    return false;
  if (size != expected_size) {
    if (error && error_size)
      snprintf(error, error_size,
               "downloaded size %llu does not match the expected %llu",
               size, expected_size);
    return false;
  }
  if (!sha256_matches(digest, expected_sha256)) {
    set_error(error, error_size, "SHA-256 mismatch for the downloaded asset");
    return false;
  }

  return cdm_update_verify_digest_hex(digest, signature, error, error_size);
}

#ifndef _WIN32
typedef struct {
  FILE *file;
  pid_t child;
} ArchiveStream;

static bool failpoint_hit(const char *name) {
#ifdef CDM_ENABLE_TEST_FAILPOINTS
  const char *value = getenv("CDM_UPDATE_FAILPOINT");
  return value && value[0] && strcmp(value, name) == 0;
#else
  (void)name;
  return false;
#endif
}

/* Archive reading -------------------------------------------------------- */

static bool archive_open(const char *path, ArchiveStream *stream, char *error,
                         size_t error_size) {
  memset(stream, 0, sizeof(*stream));
  stream->child = -1;

  FILE *plain = fopen(path, "rb");
  if (!plain) {
    set_error(error, error_size, "could not open the downloaded archive");
    return false;
  }
  unsigned char magic[2] = {0};
  size_t got = fread(magic, 1, sizeof(magic), plain);
  bool gzip = got == 2 && magic[0] == 0x1f && magic[1] == 0x8b;
  if (!gzip) {
    if (fseek(plain, 0, SEEK_SET) != 0) {
      fclose(plain);
      set_error(error, error_size, "could not rewind the downloaded archive");
      return false;
    }
    stream->file = plain;
    return true;
  }
  fclose(plain);

  int descriptors[2];
  if (pipe(descriptors) != 0) {
    set_error(error, error_size, "could not decompress the downloaded archive");
    return false;
  }
  pid_t child = fork();
  if (child < 0) {
    close(descriptors[0]);
    close(descriptors[1]);
    set_error(error, error_size, "could not decompress the downloaded archive");
    return false;
  }
  if (child == 0) {
    close(descriptors[0]);
    if (dup2(descriptors[1], STDOUT_FILENO) < 0)
      _exit(127);
    close(descriptors[1]);
    execlp("gzip", "gzip", "-dc", "--", path, (char *)NULL);
    _exit(127);
  }
  close(descriptors[1]);
  FILE *pipe_file = fdopen(descriptors[0], "rb");
  if (!pipe_file) {
    close(descriptors[0]);
    (void)waitpid(child, NULL, 0);
    set_error(error, error_size, "could not decompress the downloaded archive");
    return false;
  }
  stream->file = pipe_file;
  stream->child = child;
  return true;
}

static void archive_close(ArchiveStream *stream) {
  if (!stream || !stream->file)
    return;
  fclose(stream->file);
  stream->file = NULL;
  if (stream->child > 0) {
    (void)waitpid(stream->child, NULL, 0);
    stream->child = -1;
  }
}

static bool read_exact(FILE *file, unsigned char *buffer, size_t length) {
  size_t used = 0;
  while (used < length) {
    size_t got = fread(buffer + used, 1, length - used, file);
    if (got == 0)
      return false;
    used += got;
  }
  return true;
}

static bool parse_octal(const unsigned char *field, size_t length,
                        unsigned long long *out) {
  size_t start = 0;
  while (start < length && (field[start] == ' ' || field[start] == '\0'))
    start++;
  unsigned long long value = 0;
  bool seen = false;
  for (size_t i = start; i < length; i++) {
    unsigned char c = field[i];
    if (c == '\0' || c == ' ') {
      if (seen)
        break;
      continue;
    }
    if (c < '0' || c > '7')
      return false;
    if (value > (ULLONG_MAX >> 3))
      return false;
    value = (value << 3) | (unsigned long long)(c - '0');
    seen = true;
  }
  if (!seen)
    return false;
  *out = value;
  return true;
}

static bool tar_checksum_ok(const unsigned char *header) {
  unsigned long long stored = 0;
  if (!parse_octal(header + 148, 8, &stored))
    return false;
  unsigned long long computed = 0;
  for (size_t i = 0; i < CDM_TAR_BLOCK; i++) {
    unsigned char c = (i >= 148 && i < 156) ? ' ' : header[i];
    computed += c;
  }
  return stored == computed;
}

static bool is_zero_block(const unsigned char *block) {
  for (size_t i = 0; i < CDM_TAR_BLOCK; i++) {
    if (block[i] != 0)
      return false;
  }
  return true;
}

static bool component_allowed(const char *path) {
  const char *slash = strchr(path, '/');
  if (!slash)
    return strcmp(path, "cdm") == 0 || strcmp(path, "cdm-gui") == 0 ||
           strcmp(path, "bin") == 0 || strcmp(path, "lib") == 0 ||
           strcmp(path, "lib64") == 0 || strcmp(path, "share") == 0;
  size_t length = (size_t)(slash - path);
  return (length == 3 && strncmp(path, "bin", 3) == 0) ||
         (length == 3 && strncmp(path, "lib", 3) == 0) ||
         (length == 5 && strncmp(path, "lib64", 5) == 0) ||
         (length == 5 && strncmp(path, "share", 5) == 0);
}

/**
 * Normalise an archive member path and apply the allowlist.
 *
 * Rejects absolute paths, backslashes, control characters, empty components,
 * `.`, `..`, and anything outside the layout allowlist.
 */
static bool normalise_member(const char *raw, const char *version, char *out,
                             size_t out_size, char *error, size_t error_size) {
  size_t length = strlen(raw);
  if (length == 0 || length >= CDM_TAR_MAX_PATH) {
    set_error(error, error_size, "archive entry has an invalid path");
    return false;
  }
  while (length > 0 && raw[length - 1] == '/')
    length--;
  if (length == 0) {
    set_error(error, error_size, "archive entry has an empty path");
    return false;
  }

  char work[CDM_TAR_MAX_PATH];
  memcpy(work, raw, length);
  work[length] = '\0';

  const char *start = work;
  while (start[0] == '.' && start[1] == '/')
    start += 2;
  if (start[0] == '/') {
    set_error(error, error_size, "archive entry uses an absolute path");
    return false;
  }

  char wrapper[CDM_UPDATE_APPLY_VERSION_MAX + 8];
  snprintf(wrapper, sizeof(wrapper), "cdm-%s", version);
  size_t wrapper_length = strlen(wrapper);

  char normalised[CDM_TAR_MAX_PATH];
  size_t used = 0;
  bool dropped_wrapper = false;
  const char *cursor = start;
  while (*cursor) {
    const char *slash = strchr(cursor, '/');
    size_t piece = slash ? (size_t)(slash - cursor) : strlen(cursor);
    if (piece == 0) {
      set_error(error, error_size, "archive entry has an empty path component");
      return false;
    }
    if (piece == 1 && cursor[0] == '.') {
      set_error(error, error_size, "archive entry contains a '.' component");
      return false;
    }
    if (piece == 2 && cursor[0] == '.' && cursor[1] == '.') {
      set_error(error, error_size, "archive entry escapes the install root");
      return false;
    }
    for (size_t i = 0; i < piece; i++) {
      unsigned char c = (unsigned char)cursor[i];
      if (c < 0x20 || c == 0x7f || c == '\\') {
        set_error(error, error_size, "archive entry has an invalid character");
        return false;
      }
    }
    if (!dropped_wrapper && used == 0 && piece == wrapper_length &&
        strncmp(cursor, wrapper, wrapper_length) == 0) {
      dropped_wrapper = true;
      cursor += piece;
      if (*cursor == '/')
        cursor++;
      continue;
    }
    if (used != 0) {
      if (used + 1 >= sizeof(normalised))
        goto too_long;
      normalised[used++] = '/';
    }
    if (used + piece >= sizeof(normalised))
      goto too_long;
    memcpy(normalised + used, cursor, piece);
    used += piece;
    cursor += piece;
    if (*cursor == '/')
      cursor++;
  }

  normalised[used] = '\0';
  if (used == 0) {
    if (dropped_wrapper) {
      out[0] = '\0';
      return true;
    }
    set_error(error, error_size, "archive entry has an empty path");
    return false;
  }
  if (!component_allowed(normalised)) {
    if (error && error_size)
      snprintf(error, error_size,
               "archive entry '%s' is outside the install allowlist",
               normalised);
    return false;
  }
  if (used >= out_size) {
    set_error(error, error_size, "archive entry path is too long");
    return false;
  }
  memcpy(out, normalised, used + 1);
  return true;

too_long:
  set_error(error, error_size, "archive entry path is too long");
  return false;
}

static bool ensure_directory(const char *path) {
  struct stat info;
  if (lstat(path, &info) == 0)
    return S_ISDIR(info.st_mode);
  return mkdir(path, 0755) == 0;
}

static bool ensure_parents(const char *base, const char *relative, char *out,
                           size_t out_size, char *error, size_t error_size) {
  int written = snprintf(out, out_size, "%s/%s", base, relative);
  if (written < 0 || (size_t)written >= out_size) {
    set_error(error, error_size, "archive entry path is too long");
    return false;
  }
  char path[CDM_UPDATE_APPLY_PATH_MAX];
  snprintf(path, sizeof(path), "%s", base);
  for (const char *cursor = relative; *cursor;) {
    const char *slash = strchr(cursor, '/');
    size_t piece = slash ? (size_t)(slash - cursor) : strlen(cursor);
    size_t length = strlen(path);
    if (length + 1 + piece >= sizeof(path)) {
      set_error(error, error_size, "archive entry path is too long");
      return false;
    }
    path[length] = '/';
    memcpy(path + length + 1, cursor, piece);
    path[length + 1 + piece] = '\0';
    if (slash) {
      if (!ensure_directory(path)) {
        set_error(error, error_size, "could not create an archive directory");
        return false;
      }
    }
    cursor += piece;
    if (*cursor == '/')
      cursor++;
  }
  return true;
}

static bool copy_entry(FILE *file, int output, unsigned long long size,
                       char *error, size_t error_size) {
  unsigned char buffer[CDM_TAR_COPY_BUFFER];
  unsigned long long remaining = size;
  while (remaining > 0) {
    size_t chunk = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
    if (!read_exact(file, buffer, chunk)) {
      set_error(error, error_size, "archive ended before the file was complete");
      return false;
    }
    size_t written = 0;
    while (written < chunk) {
      ssize_t got = write(output, buffer + written, chunk - written);
      if (got < 0 && errno == EINTR)
        continue;
      if (got <= 0) {
        set_error(error, error_size, "could not write an archive file");
        return false;
      }
      written += (size_t)got;
    }
    remaining -= chunk;
  }
  return true;
}

static bool skip_entry(FILE *file, unsigned long long size, char *error,
                       size_t error_size) {
  unsigned char buffer[CDM_TAR_COPY_BUFFER];
  unsigned long long remaining = size;
  while (remaining > 0) {
    size_t chunk = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
    if (!read_exact(file, buffer, chunk)) {
      set_error(error, error_size, "archive is truncated");
      return false;
    }
    remaining -= chunk;
  }
  return true;
}

static bool skip_padding(FILE *file, unsigned long long size, char *error,
                         size_t error_size) {
  unsigned long long padding = (CDM_TAR_BLOCK - (size % CDM_TAR_BLOCK)) %
                               CDM_TAR_BLOCK;
  return padding == 0 || skip_entry(file, padding, error, error_size);
}

bool cdm_update_extract_archive(const char *archive, const char *destination,
                                const char *version, char *error,
                                size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!archive || !destination || !version || !version[0]) {
    set_error(error, error_size, "missing archive or destination");
    return false;
  }
  struct stat info;
  if (stat(destination, &info) != 0 || !S_ISDIR(info.st_mode)) {
    set_error(error, error_size, "the staging directory is missing");
    return false;
  }

  ArchiveStream stream;
  if (!archive_open(archive, &stream, error, error_size))
    return false;

  bool ok = false;
  size_t entries = 0;
  unsigned long long total = 0;
  unsigned char header[CDM_TAR_BLOCK];
  bool saw_entry = false;

  for (;;) {
    size_t got = fread(header, 1, CDM_TAR_BLOCK, stream.file);
    if (got == 0 && saw_entry && feof(stream.file)) {
      ok = true;
      break;
    }
    if (got != CDM_TAR_BLOCK) {
      set_error(error, error_size, "the archive has a truncated header");
      break;
    }
    if (is_zero_block(header)) {
      ok = true;
      break;
    }
    saw_entry = true;
    if (++entries > CDM_TAR_MAX_ENTRIES) {
      set_error(error, error_size, "the archive has too many entries");
      break;
    }
    if (!tar_checksum_ok(header)) {
      set_error(error, error_size, "the archive header checksum is invalid");
      break;
    }

    unsigned long long size = 0;
    if (!parse_octal(header + 124, 12, &size)) {
      set_error(error, error_size, "the archive has an invalid entry size");
      break;
    }
    if (size > CDM_TAR_MAX_TOTAL_BYTES ||
        total + size > CDM_TAR_MAX_TOTAL_BYTES) {
      set_error(error, error_size, "the archive is larger than the size limit");
      break;
    }
    total += size;

    char raw_name[CDM_TAR_MAX_PATH];
    const unsigned char *prefix = header + 345;
    bool has_prefix = strncmp((const char *)header + 257, "ustar", 5) == 0 &&
                      prefix[0] != '\0';
    if (has_prefix) {
      char prefix_text[156];
      memcpy(prefix_text, prefix, 155);
      prefix_text[155] = '\0';
      snprintf(raw_name, sizeof(raw_name), "%s/%.*s", prefix_text, 100,
               (const char *)header);
    } else {
      snprintf(raw_name, sizeof(raw_name), "%.*s", 100, (const char *)header);
    }

    char type = (char)header[156];
    if (type == '\0')
      type = '0';

    if (type == '5') {
      char relative[CDM_TAR_MAX_PATH];
      if (!normalise_member(raw_name, version, relative, sizeof(relative),
                            error, error_size))
        break;
      if (relative[0] == '\0') {
        if (!skip_entry(stream.file, size, error, error_size) ||
            !skip_padding(stream.file, size, error, error_size))
          break;
        continue;
      }
      char full[CDM_UPDATE_APPLY_PATH_MAX];
      if (!ensure_parents(destination, relative, full, sizeof(full), error,
                          error_size))
        break;
      if (!ensure_directory(full)) {
        set_error(error, error_size, "could not create an archive directory");
        break;
      }
      if (!skip_entry(stream.file, size, error, error_size))
        break;
      continue;
    }

    if (type != '0') {
      set_error(error, error_size,
                "the archive contains a link or special file, which is not "
                "allowed");
      break;
    }

    char relative[CDM_TAR_MAX_PATH];
    if (!normalise_member(raw_name, version, relative, sizeof(relative), error,
                          error_size))
      break;
    if (relative[0] == '\0') {
      if (!skip_entry(stream.file, size, error, error_size) ||
          !skip_padding(stream.file, size, error, error_size))
        break;
      continue;
    }

    char full[CDM_UPDATE_APPLY_PATH_MAX];
    if (!ensure_parents(destination, relative, full, sizeof(full), error,
                        error_size))
      break;

    unsigned long long mode = 0;
    (void)parse_octal(header + 100, 8, &mode);
    mode_t permissions = (mode & 0111) ? 0755 : 0644;

    int output = open(full, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW |
                                O_CLOEXEC,
                      permissions);
    if (output < 0) {
      set_error(error, error_size, "could not create an archive file");
      break;
    }
    bool copied = copy_entry(stream.file, output, size, error, error_size);
    if (fsync(output) != 0)
      copied = false;
    if (close(output) != 0)
      copied = false;
    if (!copied) {
      (void)unlink(full);
      if (error && error_size && !error[0])
        set_error(error, error_size, "could not write an archive file");
      break;
    }
    if (!skip_padding(stream.file, size, error, error_size))
      break;
  }

  archive_close(&stream);
  return ok;
}

/* Staging ---------------------------------------------------------------- */

static void remove_tree(const char *path) {
  if (!path || !path[0])
    return;
  struct stat info;
  if (lstat(path, &info) != 0)
    return;
  if (!S_ISDIR(info.st_mode)) {
    (void)unlink(path);
    return;
  }
  DIR *directory = opendir(path);
  if (directory) {
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
      if (strcmp(entry->d_name, ".") == 0 ||
          strcmp(entry->d_name, "..") == 0)
        continue;
      char child[CDM_UPDATE_APPLY_PATH_MAX];
      if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) <
          (int)sizeof(child))
        remove_tree(child);
    }
    closedir(directory);
  }
  (void)rmdir(path);
}

static bool fsync_directory(const char *path) {
  int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0)
    return false;
  bool ok = fsync(fd) == 0;
  close(fd);
  return ok;
}

bool cdm_update_stage_archive(const char *archive, const char *root,
                              const char *version, char *error,
                              size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!archive || !root || !root[0] || !version || !version[0]) {
    set_error(error, error_size, "missing archive, root, or version");
    return false;
  }
  if (!cdm_semver_valid(version)) {
    set_error(error, error_size, "the update version is not valid SemVer");
    return false;
  }
  char versions[CDM_UPDATE_APPLY_PATH_MAX];
  if (snprintf(versions, sizeof(versions), "%s/versions", root) >=
      (int)sizeof(versions)) {
    set_error(error, error_size, "the install path is too long");
    return false;
  }
  if (cdm_path_create(root) != 0 || cdm_path_create(versions) != 0) {
    set_error(error, error_size, "could not create the install directory");
    return false;
  }

  char staging[CDM_UPDATE_APPLY_PATH_MAX];
  if (snprintf(staging, sizeof(staging), "%s/.stage-%s-XXXXXX", root,
               version) >= (int)sizeof(staging)) {
    set_error(error, error_size, "the install path is too long");
    return false;
  }
  if (!mkdtemp(staging)) {
    set_error(error, error_size, "could not create the staging directory");
    return false;
  }

  bool ok = cdm_update_extract_archive(archive, staging, version, error,
                                       error_size);
  if (ok) {
    char binary[CDM_UPDATE_APPLY_PATH_MAX];
    struct stat info;
    if (snprintf(binary, sizeof(binary), "%s/bin/cdm", staging) >=
            (int)sizeof(binary) ||
        stat(binary, &info) != 0 || !S_ISREG(info.st_mode)) {
      set_error(error, error_size, "the archive has no bin/cdm");
      ok = false;
    }
  }
  if (ok && failpoint_hit("after-extract")) {
    set_error(error, error_size,
              "injected failure after extraction (test failpoint)");
    ok = false;
  }
  if (!ok) {
    remove_tree(staging);
    return false;
  }

  char target[CDM_UPDATE_APPLY_PATH_MAX];
  if (snprintf(target, sizeof(target), "%s/%s", versions, version) >=
      (int)sizeof(target)) {
    remove_tree(staging);
    set_error(error, error_size, "the install path is too long");
    return false;
  }

  char backup[CDM_UPDATE_APPLY_PATH_MAX];
  backup[0] = '\0';
  struct stat existing;
  if (lstat(target, &existing) == 0) {
    if (snprintf(backup, sizeof(backup), "%s/.old-%s-%ld", versions, version,
                 (long)getpid()) >= (int)sizeof(backup)) {
      remove_tree(staging);
      set_error(error, error_size, "the install path is too long");
      return false;
    }
    remove_tree(backup);
    if (rename(target, backup) != 0) {
      remove_tree(staging);
      set_error(error, error_size, "could not replace the staged version");
      return false;
    }
  }

  if (rename(staging, target) != 0) {
    if (backup[0])
      (void)rename(backup, target);
    remove_tree(staging);
    set_error(error, error_size, "could not move the staged version into place");
    return false;
  }
  if (backup[0])
    remove_tree(backup);
  (void)fsync_directory(versions);
  return true;
}

CdmUpdateApplyStatus cdm_update_apply_archive(
    const char *archive, const char *root, const char *version,
    unsigned long long expected_size, const char *sha256, const char *signature,
    char *error, size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (!cdm_update_verify_file(archive, expected_size, sha256, signature, error,
                              error_size))
    return CDM_UPDATE_APPLY_VERIFY_FAILED;
  if (!cdm_update_stage_archive(archive, root, version, error, error_size))
    return CDM_UPDATE_APPLY_ERROR;
  if (failpoint_hit("before-swap")) {
    set_error(error, error_size,
              "injected failure before activation (test failpoint)");
    return CDM_UPDATE_APPLY_ERROR;
  }
  char previous[CDM_UPDATE_APPLY_VERSION_MAX];
  if (!cdm_platform_update_activate(root, version, previous, sizeof(previous),
                                    error, error_size))
    return CDM_UPDATE_APPLY_ERROR;
  return CDM_UPDATE_APPLY_OK;
}

bool cdm_update_rollback_archive(const char *root, char *restored,
                                 size_t restored_size, char *error,
                                 size_t error_size) {
  if (error && error_size)
    error[0] = '\0';
  if (restored && restored_size)
    restored[0] = '\0';
  if (!root || !root[0] || !restored || restored_size == 0) {
    set_error(error, error_size, "missing install root");
    return false;
  }
  char previous[CDM_UPDATE_APPLY_VERSION_MAX];
  if (!cdm_platform_update_previous(root, previous, sizeof(previous))) {
    set_error(error, error_size, "no previous version is recorded");
    return false;
  }
  char active[CDM_UPDATE_APPLY_VERSION_MAX];
  if (!cdm_platform_update_activate(root, previous, active, sizeof(active),
                                    error, error_size))
    return false;
  snprintf(restored, restored_size, "%s", previous);
  return true;
}

/* Install root ----------------------------------------------------------- */

bool cdm_update_install_root_valid(const char *root) {
  if (!root || !root[0])
    return false;
  char path[CDM_UPDATE_APPLY_PATH_MAX];
  struct stat info;
  if (snprintf(path, sizeof(path), "%s/versions", root) >= (int)sizeof(path) ||
      stat(path, &info) != 0 || !S_ISDIR(info.st_mode))
    return false;
  if (snprintf(path, sizeof(path), "%s/current", root) >= (int)sizeof(path) ||
      lstat(path, &info) != 0 || !S_ISLNK(info.st_mode))
    return false;
  return true;
}

bool cdm_update_find_install_root(const char *exe_path, char *out,
                                  size_t out_size) {
  if (!out || out_size == 0)
    return false;
  out[0] = '\0';

  char executable[PATH_MAX];
  if (exe_path && exe_path[0]) {
    snprintf(executable, sizeof(executable), "%s", exe_path);
  } else {
    get_self_exe_path(executable, sizeof(executable));
  }
  if (!executable[0])
    return false;
  char *slash = strrchr(executable, '/');
  if (!slash)
    return false;
  *slash = '\0';

  char real_executable[PATH_MAX];
  if (!realpath(executable, real_executable))
    snprintf(real_executable, sizeof(real_executable), "%s", executable);

  char directory[PATH_MAX];
  snprintf(directory, sizeof(directory), "%s", executable);
  char fallback[PATH_MAX];
  fallback[0] = '\0';

  for (int depth = 0; depth < 8; depth++) {
    if (cdm_update_install_root_valid(directory)) {
      if (!fallback[0])
        snprintf(fallback, sizeof(fallback), "%s", directory);
      char current[PATH_MAX];
      char resolved[PATH_MAX];
      if (snprintf(current, sizeof(current), "%s/current", directory) <
              (int)sizeof(current) &&
          realpath(current, resolved)) {
        size_t length = strlen(resolved);
        if (strncmp(real_executable, resolved, length) == 0 &&
            (real_executable[length] == '\0' ||
             real_executable[length] == '/')) {
          snprintf(out, out_size, "%s", directory);
          return true;
        }
      }
    }
    char *parent = strrchr(directory, '/');
    if (!parent)
      break;
    if (parent == directory) {
      directory[1] = '\0';
      break;
    }
    *parent = '\0';
  }

  if (fallback[0]) {
    snprintf(out, out_size, "%s", fallback);
    return true;
  }
  return false;
}

bool cdm_update_install_root(char *out, size_t out_size) {
  if (!out || out_size == 0)
    return false;
  out[0] = '\0';
  const char *override = getenv("CDM_UPDATE_INSTALL_ROOT");
  if (override && override[0]) {
    snprintf(out, out_size, "%s", override);
    return cdm_update_install_root_valid(out);
  }
  return cdm_update_find_install_root(NULL, out, out_size);
}

#endif /* !_WIN32 */
