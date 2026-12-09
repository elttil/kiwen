// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdlib.h>

// The "C" locale: one byte is one character, and only ASCII is valid.

int mbtowc(wchar_t *pwc, const char *s, size_t n) {
  if (!s) {
    return 0;
  }
  if (0 == n) {
    return -1;
  }
  unsigned char c = (unsigned char)*s;
  if (c >= 0x80) {
    errno = EILSEQ;
    return -1;
  }
  if (pwc) {
    *pwc = c;
  }
  return c ? 1 : 0;
}

int mblen(const char *s, size_t n) {
  return mbtowc(NULL, s, n);
}

int wctomb(char *s, wchar_t wc) {
  if (!s) {
    return 0;
  }
  if (wc < 0 || wc >= 0x80) {
    errno = EILSEQ;
    return -1;
  }
  *s = (char)wc;
  return 1;
}

size_t wcstombs(char *dst, const wchar_t *src, size_t n) {
  size_t i = 0;
  for (; NULL == dst || i < n; i++) {
    if (src[i] < 0 || src[i] >= 0x80) {
      errno = EILSEQ;
      return (size_t)-1;
    }
    if (dst) {
      dst[i] = (char)src[i];
    }
    if (0 == src[i]) {
      break;
    }
  }
  return i;
}
