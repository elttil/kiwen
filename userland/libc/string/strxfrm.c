// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>

// Only the "C" locale exists, where the transformed string is the string.
size_t strxfrm(char *__restrict dst, const char *__restrict src, size_t n) {
  size_t length = strlen(src);
  if (n > 0) {
    size_t copy = (length < n) ? length : n - 1;
    memcpy(dst, src, copy);
    dst[copy] = '\0';
  }
  return length;
}
