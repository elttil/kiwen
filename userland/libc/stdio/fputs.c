// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <string.h>

int fputs(const char *s, FILE *stream) {
  size_t len = strlen(s);
  if (0 == len) {
    return 0;
  }
  if (0 == fwrite(s, 1, len, stream)) {
    return EOF;
  }
  return (int)len;
}
