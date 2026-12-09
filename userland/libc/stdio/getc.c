// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

int getc(FILE *stream) {
  return fgetc(stream);
}
