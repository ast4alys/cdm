// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Opu Hossain

#include "ipc_transport_unix.h"
#include "ipc_socket.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int ipc_unix_connect(const char *path) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;

  size_t path_len = strlen(path);
  struct sockaddr_un addr = {0};
  if (path_len == 0 || path_len >= sizeof(addr.sun_path)) {
    close(fd);
    errno = ENAMETOOLONG;
    return -1;
  }

  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, path, path_len + 1);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return -1;
  }
  return fd;
}

int ipc_read_exact(int fd, void *buf, size_t len) {
  size_t remaining = len;
  char *ptr = (char *)buf;
  while (remaining > 0) {
    ssize_t n = read(fd, ptr, remaining);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (n == 0)
      return -1; /* connection closed */
    remaining -= (size_t)n;
    ptr += n;
  }
  return 0;
}

int ipc_write_exact(int fd, const void *buf, size_t len) {
  size_t remaining = len;
  const char *ptr = (const char *)buf;
  while (remaining > 0) {
#if defined(MSG_NOSIGNAL)
    ssize_t n = send(fd, ptr, remaining, MSG_NOSIGNAL);
#else
    ssize_t n = write(fd, ptr, remaining);
#endif
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (n == 0)
      return -1;
    remaining -= (size_t)n;
    ptr += n;
  }
  return 0;
}
