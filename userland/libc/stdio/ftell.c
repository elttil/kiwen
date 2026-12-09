// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>

static long ftell_unlocked(FILE *stream) {
  if (!stream->seek) {
    errno = ESPIPE;
    return -1;
  }
  long position = stream->seek(stream, 0, SEEK_CUR);
  if (position < 0) {
    return position;
  }
  // A pushed-back byte has not been read yet.
  return position - (stream->has_buffered_char ? 1 : 0);
}

long ftell(FILE *stream) {
  flockfile(stream);
  long rc = ftell_unlocked(stream);
  funlockfile(stream);
  return rc;
}
