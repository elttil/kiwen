// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2025 Anton Kling <anton@kling.gg>
#include <string.h>

char *strchr(const char *s, int c) {
  for (; *s; s++) {
    if (*s == (char)c) {
      return (char *)s;
    }
  }
  if ((char)c == '\0') {
    return (char *)s;
  }
  return NULL;
}
