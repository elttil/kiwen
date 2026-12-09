// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <stddef.h>
#include <strings.h>

int strncasecmp(const char *s1, const char *s2, size_t n) {
  const unsigned char *a = (const unsigned char *)s1;
  const unsigned char *b = (const unsigned char *)s2;
  for (; n > 0; n--, a++, b++) {
    int d = tolower(*a) - tolower(*b);
    if (0 != d || '\0' == *a) {
      return d;
    }
  }
  return 0;
}
