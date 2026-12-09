// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2025 Anton Kling <anton@kling.gg>
#include <string.h>

char *strrchr(const char *s, int c) {
  char *last = NULL;
  for (; *s; s++) {
    if (*s == (char)c) {
      last = (char *)s;
    }
  }
  if ((char)c == '\0') {
    last = (char *)s;
  }
  return last;
}
