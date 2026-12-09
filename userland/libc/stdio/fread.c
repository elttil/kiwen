// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>
#include <sys/types.h>

static size_t fread_unlocked(void *ptr, size_t size, size_t nmemb,
                             FILE *stream) {
  // FIXME: Check for overflow
  size_t bytes_to_read = nmemb * size;
  if (0 == bytes_to_read) {
    return 0;
  }
  if (!stream->can_read) {
    stream->has_error = 1;
    errno = EBADF;
    return 0;
  }
  unsigned char *p = ptr;
  size_t got = 0;
  // The byte ungetc() pushed back comes first.
  if (stream->has_buffered_char) {
    stream->has_buffered_char = 0;
    *p++ = (unsigned char)stream->buffered_char;
    got = 1;
  }
  if (got < bytes_to_read) {
    got += stream->read(stream, p, bytes_to_read - got);
  }
  // On  success, fread() return the number of items read
  return got / size;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream) {
  flockfile(stream);
  size_t rc = fread_unlocked(ptr, size, nmemb, stream);
  funlockfile(stream);
  return rc;
}
