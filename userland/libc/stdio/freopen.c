// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// The FILE keeps its address, which is the whole point: stdout stays stdout.
FILE *freopen(const char *path, const char *mode, FILE *stream) {
  if (NULL == path) {
    errno = EBADF;
    return NULL;
  }
  FILE *fresh = fopen(path, mode);
  if (!fresh) {
    return NULL;
  }
  fflush(stream);
  __stdio_unregister(stream);
  close(stream->fd);
  free(stream->cookie);
  if (stream->write_buffer_owned) {
    free(stream->write_buffer);
  }
  free(stream->read_buffer);

  __stdio_unregister(fresh);
  volatile int lock = stream->lock;
  void *lock_owner = stream->lock_owner;
  int lock_count = stream->lock_count;
  *stream = *fresh;
  stream->lock = lock;
  stream->lock_owner = lock_owner;
  stream->lock_count = lock_count;
  stream->next_stream = NULL;
  free(fresh);
  __stdio_register(stream);
  return stream;
}
