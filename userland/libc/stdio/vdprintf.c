// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

size_t min(size_t a, size_t b) {
  return (a < b) ? a : b;
}

int vdprintf(int fd, const char *format, va_list ap) {
  FILE f = {
      .write = write_fd,
      .fd = fd,
      .fflush = fflush_fd,
      .write_buffer = NULL,
      .read_buffer = NULL,
  };
  int rc = vfprintf(&f, format, ap);
  // This FILE dies with the frame, so it must drain here.
  fflush_fd(&f);
  free(f.write_buffer);
  free(f.read_buffer);
  return rc;
}
