// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "finalize.h"

#include "../platform/file_io.h"
#include <openssl/evp.h>
#include "../utils/log.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define HASH_READ_BUF_SIZE 65536

/* Helpers */

/**
 * Case‑insensitive hexadecimal string equality.
 *
 * Portable – avoids strcasecmp (POSIX) / _stricmp (MSVC) branching.
 *
 * @return true if the two strings are equal ignoring case.
 */
static bool hex_equals_ci(const char *a, const char *b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z')
      ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z')
      cb = (char)(cb - 'A' + 'a');
    if (ca != cb)
      return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

bool engine_checksum_stream(FILE *file, const char *expected, uint64_t *bytes) {
  if (!file || !expected) return false;
  const EVP_MD *algorithm;
  switch (strlen(expected)) {
  case 32: algorithm = EVP_md5(); break;
  case 40: algorithm = EVP_sha1(); break;
  case 64: algorithm = EVP_sha256(); break;
  case 128: algorithm = EVP_sha512(); break;
  default: return false;
  }
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  bool ok = ctx && EVP_DigestInit_ex(ctx, algorithm, NULL) == 1;
  unsigned char buf[HASH_READ_BUF_SIZE], digest[EVP_MAX_MD_SIZE];
  uint64_t total = 0;
  size_t n;
  while (ok && (n = fread(buf, 1, sizeof(buf), file)) > 0) {
    ok = EVP_DigestUpdate(ctx, buf, n) == 1;
    total += n;
  }
  unsigned int size = 0;
  ok = ok && !ferror(file) && EVP_DigestFinal_ex(ctx, digest, &size) == 1;
  EVP_MD_CTX_free(ctx);
  if (!ok) return false;
  char hex[EVP_MAX_MD_SIZE * 2 + 1];
  for (unsigned i = 0; i < size; ++i)
    snprintf(hex + i * 2, 3, "%02x", digest[i]);
  if (bytes) *bytes = total;
  return hex_equals_ci(hex, expected);
}

static int verify_output(const char *dest_path, uint64_t actual_size,
                         uint64_t expected_size, const char *expected_sha256_hex,
                         FILE *file) {
  if (expected_size && actual_size != expected_size) {
    LOG_ERROR("Size mismatch! Expected %llu bytes, got %llu bytes.",
              (unsigned long long)expected_size, (unsigned long long)actual_size);
    return -1;
  }

  if (expected_sha256_hex && expected_sha256_hex[0] != '\0') {
    uint64_t bytes = UINT64_MAX;
    if (!engine_checksum_stream(file, expected_sha256_hex, &bytes)) {
      LOG_ERROR("Checksum verification failed for %s", dest_path);
      return bytes == actual_size ? ENGINE_DIGEST_MISMATCH : -1;
    }
    LOG_INFO("Checksum verified for %s", dest_path);
  }

  return 0;
}

int engine_finalize(const char *dest_path, uint64_t expected_size,
                    const char *expected_sha256_hex) {
  uint64_t actual_size = expected_size ? file_get_size(dest_path) : 0;
  FILE *file = actual_size == expected_size &&
                       expected_sha256_hex && *expected_sha256_hex
                   ? file_fopen(dest_path, "rb") : NULL;
  int result = verify_output(dest_path, actual_size, expected_size,
                             expected_sha256_hex, file);
  if (file)
    fclose(file);
  return result == 0 ? 0 : -1;
}

int engine_verify_http(const char *partial, const FileIdentity *identity,
                       uint64_t size, const char *sha256) {
  uint64_t actual_size;
#ifdef _WIN32
  FILE *file = file_download_read_owned(partial, identity, &actual_size);
#else
  int fd = open(partial, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return -1;
  FileIdentity actual;
  FILE *file = file_handle_identity(fd, &actual) &&
               actual.device == identity->device && actual.inode == identity->inode &&
               file_handle_size(fd, &actual_size) ? fdopen(fd, "rb") : NULL;
  if (!file)
    close(fd);
#endif
  if (!file)
    return -1;
  int result = actual_size == size
                   ? verify_output(partial, actual_size, size, sha256, file) : -1;
  fclose(file);
  return result;
}

int engine_publish_http(const char *partial, const char *destination,
                        const FileIdentity *identity, uint64_t size) {
  uint64_t actual;
  int status = file_download_owned_status(partial, identity, &actual);
  if (status == 1 && actual == size)
    return file_download_move_owned(partial, destination, identity);
  /* Recovery after the atomic rename, before the scheduler commits DONE. */
  return status == 0 &&
         file_download_owned_status(destination, identity, &actual) == 1 &&
         actual == size ? 0 : -1;
}

#ifdef _WIN32
int engine_finalize_owned(const char *dest_path, uint64_t expected_size,
                          const char *expected_sha256_hex,
                          const FileIdentity *identity) {
  uint64_t actual_size;
  FILE *file = file_download_read_owned(dest_path, identity, &actual_size);
  if (!file)
    return -1;
  int result = verify_output(dest_path, actual_size, expected_size,
                             expected_sha256_hex, file);
  fclose(file);
  return result == 0 ? 0 : -1;
}

int engine_quarantine_output(const char *path, char *out, size_t out_size) {
  return file_download_quarantine(path, NULL, out, out_size);
}
#else
int engine_quarantine_output(const char *path, char *out, size_t out_size) {
  if (!path || !out || !out_size)
    return -1;
  const char *slash = strrchr(path, '/');
  const char *name = slash ? slash + 1 : path;
  if (!*name)
    return -1;
  char directory[1024];
  size_t parent_len = slash ? (size_t)(slash - path) : 0;
  const char *parent = slash ? (parent_len ? path : "/") : ".";
  size_t copy_len = slash ? (parent_len ? parent_len : 1) : 1;
  if (copy_len + sizeof("/.quarantine") > sizeof(directory))
    return -1;
  memcpy(directory, parent, copy_len);
  directory[copy_len] = '\0';
  if (copy_len > 1 || directory[0] != '/')
    strcat(directory, "/");
  strcat(directory, ".quarantine");
  if (mkdir(directory, 0700) != 0 && errno != EEXIST)
    return -1;
  struct stat st;
  if (lstat(directory, &st) != 0 || !S_ISDIR(st.st_mode) ||
      (st.st_mode & 0077) != 0)
    return -1;
  for (unsigned int suffix = 0; suffix < 1000000; suffix++) {
    int n = suffix ? snprintf(out, out_size, "%s/%s.%u", directory,
                              name, suffix)
                   : snprintf(out, out_size, "%s/%s", directory, name);
    if (n < 0 || (size_t)n >= out_size)
      return -1;
    if (link(path, out) == 0) {
      if (unlink(path) == 0)
        return 0;
      unlink(out);
      return -1;
    }
    if (errno != EEXIST)
      return -1;
  }
  return -1;
}
#endif
