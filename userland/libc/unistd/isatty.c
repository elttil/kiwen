// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/ioctl.h>
#include <unistd.h>

int isatty(int fd) {
  struct winsize ws;
  return 0 == ioctl(fd, TIOCGWINSZ, &ws);
}
