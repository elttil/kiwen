// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

int feof(FILE *stream) {
  return stream->is_eof;
}
