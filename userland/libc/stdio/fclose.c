// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/fclose.html
int fclose(FILE *stream) {
  int result = 0;
  if (stream) {
    if (EOF == fflush(stream)) {
      result = EOF;
    }
    // Before the free, or exit() walks a dead FILE.
    __stdio_unregister(stream);
    close(stream->fd);
    free(stream->cookie);
    if (stream->write_buffer_owned) {
      free(stream->write_buffer);
    }
    free(stream->read_buffer);
  }
  free(stream);
  return result;
}
