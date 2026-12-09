// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

// Held in the FILE, never done by seeking back: a pipe cannot be re-read,
// and a seek drops the read cache.
static int ungetc_unlocked(int c, FILE *stream) {
  if (EOF == c || stream->has_buffered_char) {
    return EOF;
  }
  stream->buffered_char = (unsigned char)c;
  stream->has_buffered_char = 1;
  stream->is_eof = 0;
  return (unsigned char)c;
}

int ungetc(int c, FILE *stream) {
  flockfile(stream);
  int rc = ungetc_unlocked(c, stream);
  funlockfile(stream);
  return rc;
}
