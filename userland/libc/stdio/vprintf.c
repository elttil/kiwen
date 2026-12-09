// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

int vprintf(const char *format, va_list ap) {
  // Must share stdout's buffer: vdprintf()'s private one would reorder
  // output against putchar().
  if (!stdout) {
    return vdprintf(1, format, ap);
  }
  return vfprintf(stdout, format, ap);
}
