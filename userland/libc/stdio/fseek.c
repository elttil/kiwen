// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>

static int fseek_unlocked(FILE *stream, long offset, int whence) {
  if (!stream->seek) {
    errno = ESPIPE;
    return -1;
  }
  // SEEK_CUR is relative to what the caller has read, which excludes a
  // pushed-back byte. A seek discards the pushback, as POSIX has it.
  if (SEEK_CUR == whence && stream->has_buffered_char) {
    offset -= 1;
  }
  stream->has_buffered_char = 0;
  if (stream->seek(stream, offset, whence) < 0) {
    return -1;
  }
  stream->is_eof = 0;
  return 0;
}

int fseek(FILE *stream, long offset, int whence) {
  flockfile(stream);
  int rc = fseek_unlocked(stream, offset, whence);
  funlockfile(stream);
  return rc;
}
