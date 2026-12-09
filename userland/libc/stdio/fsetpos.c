// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

// FIXME: Error handling
int fsetpos(FILE *stream, const fpos_t *pos) {
  stream->offset_in_file = (long)(*pos);
  return 0;
}
