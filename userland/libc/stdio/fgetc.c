// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

int fgetc(FILE *stream) {
  unsigned char c;
  if (1 == fread(&c, 1, 1, stream)) {
    return c;
  }
  return EOF;
}
