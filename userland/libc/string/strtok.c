// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <string.h>

char *strtok_r(char *restrict s, const char *restrict sep,
               char **restrict state) {
  if (!s) {
    s = *state;
  }
  if (!s) {
    return NULL;
  }
  s += strspn(s, sep);
  if ('\0' == *s) {
    *state = NULL;
    return NULL;
  }
  char *e = s + strcspn(s, sep);
  if ('\0' == *e) {
    *state = NULL;
  } else {
    *e = '\0';
    *state = e + 1;
  }
  return s;
}

char *strtok(char *restrict s, const char *restrict sep) {
  static char *next;
  return strtok_r(s, sep, &next);
}
