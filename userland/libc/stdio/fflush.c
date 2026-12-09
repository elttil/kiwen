// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stdio.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/fflush.html
int fflush(FILE *stream) {
  if (!stream) {
    return __stdio_flush_all();
  }
  if (!stream->fflush) {
    return 0;
  }
  flockfile(stream);
  uint8_t had_error = stream->has_error;
  stream->has_error = 0;
  stream->fflush(stream);
  bool failed = stream->has_error;
  stream->has_error |= had_error;
  funlockfile(stream);
  return failed ? EOF : 0;
}
