// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

// FIXME: Error handling
int fgetpos(FILE *restrict stream, fpos_t *restrict pos) {
  *pos = (fpos_t)stream->offset_in_file;
  return 0;
}
