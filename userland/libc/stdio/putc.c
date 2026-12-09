// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

int putc(int c, FILE *stream) {
  return fputc(c, stream);
}
