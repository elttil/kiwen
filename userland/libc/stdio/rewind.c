// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

void rewind(FILE *stream) {
  flockfile(stream);
  (void)fseek(stream, 0L, SEEK_SET);
  stream->has_error = 0;
  funlockfile(stream);
}
