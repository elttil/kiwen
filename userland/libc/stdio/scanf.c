// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdarg.h>
#include <stdio.h>

int vscanf(const char *format, va_list ap) {
  return vfscanf(stdin, format, ap);
}

int scanf(const char *format, ...) {
  va_list ap;
  va_start(ap, format);
  int rc = vfscanf(stdin, format, ap);
  va_end(ap);
  return rc;
}
