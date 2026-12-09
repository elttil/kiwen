// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <utime.h>

int utime(const char *path, const struct utimbuf *times) {
  (void)path;
  (void)times;
  errno = ENOSYS;
  return -1;
}
