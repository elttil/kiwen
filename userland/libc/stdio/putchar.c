// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <unistd.h>

int putchar(int c) {
  if (!stdout) {
    // Before _libc_setup() builds it.
    unsigned char ch = (unsigned char)c;
    if (1 != write(1, (char *)&ch, 1)) {
      return EOF;
    }
    return c;
  }
  return fputc(c, stdout);
}
