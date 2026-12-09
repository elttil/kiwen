// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <unistd.h>

// A terminal is reached through an od it handed over, never a path.
char *ttyname(int fd) {
  if (isatty(fd)) {
    errno = ENOSYS;
  }
  return NULL;
}
