// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/setvbuf.html
// POSIX wants this before any other operation; a late call flushes rather
// than drop output.
static int setvbuf_unlocked(FILE *stream, char *restrict buf, int type,
                            size_t size) {
  if (_IOFBF != type && _IOLBF != type && _IONBF != type) {
    errno = EINVAL;
    return -1;
  }

  if (stream->fflush) {
    stream->fflush(stream);
  }

  if (_IONBF == type) {
    if (stream->write_buffer_owned) {
      free(stream->write_buffer);
    }
    stream->write_buffer_owned = 0;
    stream->write_buffer = NULL;
    stream->write_buffer_size = 0;
    stream->write_buffer_stored = 0;
    stream->buffer_mode = type;
    return 0;
  }

  if (buf && size > 0) {
    // Caller owns `buf`; libc must never free it.
    if (stream->write_buffer_owned) {
      free(stream->write_buffer);
    }
    stream->write_buffer = (unsigned char *)buf;
    stream->write_buffer_size = (uint32_t)size;
    stream->write_buffer_stored = 0;
    stream->write_buffer_owned = 0;
  } else if (size > 0 && size != stream->write_buffer_size) {
    unsigned char *n = malloc(size);
    if (!n) {
      errno = ENOMEM;
      return -1;
    }
    if (stream->write_buffer_owned) {
      free(stream->write_buffer);
    }
    stream->write_buffer = n;
    stream->write_buffer_size = (uint32_t)size;
    stream->write_buffer_stored = 0;
    stream->write_buffer_owned = 1;
  }

  stream->buffer_mode = type;
  return 0;
}

int setvbuf(FILE *stream, char *restrict buf, int type, size_t size) {
  if (!stream) {
    errno = EBADF;
    return -1;
  }
  flockfile(stream);
  int rc = setvbuf_unlocked(stream, buf, type, size);
  funlockfile(stream);
  return rc;
}
