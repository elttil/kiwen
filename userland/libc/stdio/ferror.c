// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

int ferror(FILE *stream) {
  return stream->has_error;
}
