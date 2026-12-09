// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

int fputc(int c, FILE *stream) {
  if (fwrite(&c, 1, 1, stream) > 0) {
    return c;
  }
  return EOF;
}
