// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Memstream {
  size_t buffer_usage;
  size_t capacity; // includes the NUL that always follows buffer_usage
  char *buffer;
  char **bufp;
  size_t *sizep;
};

#define MEMSTREAM_DEF_SIZE 4096

static void memstream_publish(FILE *fp) {
  struct Memstream *c = fp->cookie;
  *c->bufp = c->buffer;
  if (c->sizep) {
    *c->sizep = min((size_t)fp->offset_in_file, c->buffer_usage);
  }
}

size_t memstream_write(FILE *fp, const unsigned char *buf, size_t n) {
  struct Memstream *c = fp->cookie;
  size_t pos = (size_t)fp->offset_in_file;
  if (fp->offset_in_file < 0 || n > (size_t)LONG_MAX - pos) {
    errno = EOVERFLOW;
    fp->has_error = 1;
    return 0;
  }
  size_t end = pos + n;
  if (end >= c->capacity) {
    size_t capacity = max(c->capacity * 2, end + 1);
    char *grown = realloc(c->buffer, capacity);
    if (!grown) {
      fp->has_error = 1;
      return 0;
    }
    c->buffer = grown;
    c->capacity = capacity;
  }
  if (pos > c->buffer_usage) {
    memset(c->buffer + c->buffer_usage, 0, pos - c->buffer_usage);
  }
  memcpy(c->buffer + pos, buf, n);
  fp->offset_in_file = (long)end;
  if (end > c->buffer_usage) {
    c->buffer_usage = end;
    c->buffer[end] = '\0';
    fp->file_size = end;
  }
  memstream_publish(fp);
  return n;
}

size_t memstream_read(FILE *fp, unsigned char *buf, size_t n) {
  struct Memstream *c = fp->cookie;
  size_t pos = (size_t)fp->offset_in_file;
  size_t length_left =
      (fp->offset_in_file < 0 || pos >= c->buffer_usage) ? 0
                                                         : c->buffer_usage - pos;
  n = min(length_left, n);
  memcpy(buf, c->buffer + pos, n);
  fp->offset_in_file += n;
  if (0 == n) {
    fp->is_eof = 1;
  }
  return n;
}

int memstream_seek(FILE *stream, long offset, int whence) {
  long base;
  switch (whence) {
  case SEEK_SET:
    base = 0;
    break;
  case SEEK_CUR:
    base = stream->offset_in_file;
    break;
  case SEEK_END:
    base = (long)stream->file_size;
    break;
  default:
    errno = EINVAL;
    return -1;
  }
  long position;
  if (__builtin_add_overflow(base, offset, &position) || position > INT_MAX) {
    errno = EOVERFLOW;
    return -1;
  }
  if (position < 0) {
    errno = EINVAL;
    return -1;
  }
  stream->offset_in_file = position;
  return (int)position;
}

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/open_memstream.html
FILE *open_memstream(char **bufp, size_t *sizep) {
  struct Memstream *c = NULL;
  // calloc: fclose() frees buffer fields this function never sets.
  FILE *fp = calloc(1, sizeof(FILE));
  if (!fp) {
    return NULL;
  }

  fp->offset_in_file = 0;
  fp->buffered_char = 0;
  fp->has_buffered_char = 0;
  fp->seek = memstream_seek;
  fp->fd = -1;
  fp->is_eof = 0;
  fp->has_error = 0;
  fp->file_size = 0;
  fp->fflush = memstream_publish;

  fp->can_write = 1;
  fp->can_read = 1;

  fp->write = memstream_write;
  fp->read = memstream_read;

  c = malloc(sizeof(struct Memstream));
  if (!c) {
    goto _exit_memstream_fail;
  }

  fp->cookie = (void *)c;

  c->buffer = malloc(MEMSTREAM_DEF_SIZE);
  if (!c->buffer) {
    goto _exit_memstream_fail;
  }
  c->buffer[0] = '\0';
  c->buffer_usage = 0;
  c->capacity = MEMSTREAM_DEF_SIZE;
  c->bufp = bufp;
  c->sizep = sizep;
  memstream_publish(fp);

  return fp;
_exit_memstream_fail:
  free(c);
  free(fp);
  return NULL;
}
