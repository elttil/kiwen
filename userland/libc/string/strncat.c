// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>

char *strncat(char *s1, const char *s2, size_t n) {
  char *d = s1 + strlen(s1);
  for (; n > 0 && '\0' != *s2; n--) {
    *d++ = *s2++;
  }
  *d = '\0';
  return s1;
}
