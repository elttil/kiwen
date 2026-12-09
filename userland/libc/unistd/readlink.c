// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

// No filesystem here has symbolic links, so every path that exists is not one.
ssize_t readlink(const char *path, char *buf, size_t bufsize) {
  (void)buf;
  (void)bufsize;
  struct stat st;
  if (0 != stat(path, &st)) {
    return -1;
  }
  errno = EINVAL;
  return -1;
}
