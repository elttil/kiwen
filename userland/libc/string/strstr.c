// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <string.h>

char *strstr(const char *s1, const char *s2) {
  // If s2 points to a string with zero length, the function shall return s1.
  if ('\0' == *s2) {
    return (char *)s1;
  }
  for (; *s1; s1++) {
    const char *t1 = s1;
    const char *t2 = s2;
    for (; *t2 && *t1 == *t2; t1++, t2++)
      ;
    if ('\0' == *t2) {
      return (char *)s1;
    }
  }
  return NULL;
}
