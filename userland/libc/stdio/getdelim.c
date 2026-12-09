// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <stdlib.h>

static ssize_t getdelim_unlocked(char **lineptr, size_t *n, int delimiter,
                                 FILE *stream) {
  if (NULL == *lineptr) {
    if (!(*lineptr = malloc(256))) {
      stream->has_error = 1;
      return -1;
    }
    *n = 256;
  }
  size_t s = 0;
  for (;;) {
    char c;
    if (0 == fread(&c, 1, 1, stream)) {
      break;
    }
    if (s + 1 >= *n) {
      char *grown = realloc(*lineptr, *n + 256);
      if (!grown) {
        stream->has_error = 1;
        return -1;
      }
      *lineptr = grown;
      *n += 256;
    }
    (*lineptr)[s] = c;
    s++;
    if (c == delimiter) {
      break;
    }
  }
  (*lineptr)[s] = '\0';
  if (0 == s) {
    return -1;
  }
  return (ssize_t)s;
}

ssize_t getdelim(char **lineptr, size_t *n, int delimiter, FILE *stream) {
  flockfile(stream);
  ssize_t rc = getdelim_unlocked(lineptr, n, delimiter, stream);
  funlockfile(stream);
  return rc;
}
