// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

ssize_t recv(int fd, void *buf, size_t length, int flags) {
  if (flags) {
    errno = EOPNOTSUPP;
    return -1;
  }
  return read(fd, buf, length);
}
