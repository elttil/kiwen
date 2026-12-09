// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <string.h>

void *memchr(const void *s, int c, size_t n) {
  const unsigned char *p = s;
  unsigned char b = (unsigned char)c;
  for (; n > 0; n--, p++) {
    if (*p == b) {
      return (void *)p;
    }
  }
  return NULL;
}
