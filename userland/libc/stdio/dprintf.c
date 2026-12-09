// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

int dprintf(int fd, const char *format, ...) {
  va_list ap;
  va_start(ap, format);
  int rc = vdprintf(fd, format, ap);
  va_end(ap);
  return rc;
}
