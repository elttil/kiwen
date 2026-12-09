// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

static char *fgets_unlocked(char *s, int n, FILE *stream) {
  if (n <= 0) {
    return NULL;
  }
  int i = 0;
  while (i < n - 1) {
    char c;
    if (1 != fread(&c, 1, 1, stream)) {
      break;
    }
    s[i++] = c;
    if ('\n' == c) {
      break;
    }
  }
  if (0 == i && n > 1) {
    return NULL;
  }
  s[i] = '\0';
  return s;
}

char *fgets(char *s, int n, FILE *stream) {
  flockfile(stream);
  char *rc = fgets_unlocked(s, n, stream);
  funlockfile(stream);
  return rc;
}
