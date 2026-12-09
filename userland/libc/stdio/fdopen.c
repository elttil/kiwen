// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static FILE *fdopen_with_size(int fildes, const char *mode, u64 file_size) {
  if ('\0' == mode[0] || !strchr("rwa", mode[0])) {
    errno = EINVAL;
    return NULL;
  }
  FILE *r = calloc(1, sizeof(FILE));
  if (!r) {
    errno = ENOMEM;
    return NULL;
  }

  switch (mode[0]) {
  case 'r':
    r->can_read = 1;
    break;
  case 'w':
    r->can_write = 1;
    break;
  case 'a':
    r->can_write = 1;
    r->append = 1;
    break;
  }
  if (strchr(mode, '+')) {
    r->can_read = 1;
    r->can_write = 1;
  }

  r->read = read_fd;
  r->write = write_fd;
  r->seek = seek_fd;
  r->has_error = 0;
  r->is_eof = 0;
  r->offset_in_file = 0;
  r->file_size = file_size;
  r->cookie = NULL;
  r->fd = fildes;
  r->read_buffer = NULL;
  r->read_buffer_stored = 0;
  r->fflush = fflush_fd;
  r->has_control_over_the_fd = 0;
  r->write_buffer = NULL;
  r->write_buffer_stored = 0;
  r->write_buffer_size = 0;
  // _libc_setup() overrides this for stdout/stderr.
  r->buffer_mode = _IOFBF;
  r->next_stream = NULL;
  __stdio_register(r);
  return r;
}

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/fdopen.html
FILE *fdopen(int fildes, const char *mode) {
  struct stat s;
  if (-1 == fstat(fildes, &s)) {
    errno = EBADF;
    return NULL;
  }
  return fdopen_with_size(fildes, mode, s.st_size);
}

// For stdin/stdout/stderr: stat-ing an fd that aliases something else can
// block for its full IPC timeout before main().
FILE *fdopen_assume_stat(int fildes, const char *mode) {
  return fdopen_with_size(fildes, mode, 0);
}
