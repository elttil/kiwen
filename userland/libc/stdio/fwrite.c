// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>
#include <sys/types.h>

static size_t fwrite_unlocked(const void *ptr, size_t size, size_t nmemb,
                              FILE *stream) {
  if (0 == size || 0 == nmemb) {
    return 0;
  }
  if (!stream->can_write) {
    stream->has_error = 1;
    errno = EBADF;
    return 0;
  }
  if (!stream->has_control_over_the_fd) {
    if (stream->append) {
      fseek(stream, 0, SEEK_END);
    }
  }
  // FIXME: Check for overflow
  size_t bytes_to_write = nmemb * size;
  size_t rc = stream->write(stream, ptr, bytes_to_write);
  // On  success, fwrite() return the number of items
  // written.
  rc /= size;
  return rc;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream) {
  flockfile(stream);
  size_t rc = fwrite_unlocked(ptr, size, nmemb, stream);
  funlockfile(stream);
  return rc;
}
