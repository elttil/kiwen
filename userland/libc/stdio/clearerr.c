// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

void clearerr(FILE *stream) {
  flockfile(stream);
  stream->is_eof = 0;
  stream->has_error = 0;
  funlockfile(stream);
}
