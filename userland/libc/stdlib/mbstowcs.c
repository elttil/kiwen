// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdlib.h>

// The "C" locale: one byte is one character, and only ASCII is valid.
size_t mbstowcs(wchar_t *dst, const char *src, size_t n) {
  size_t i = 0;
  for (; NULL == dst || i < n; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c >= 0x80) {
      errno = EILSEQ;
      return (size_t)-1;
    }
    if (NULL != dst) {
      dst[i] = (wchar_t)c;
    }
    if ('\0' == c) {
      break;
    }
  }
  return i;
}
