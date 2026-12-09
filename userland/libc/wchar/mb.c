// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <wchar.h>

// The "C" locale: a byte below 0x80 is that character, anything else is
// not a character at all.

wint_t btowc(int c) {
  return (c >= 0 && c < 0x80) ? (wint_t)c : WEOF;
}

int wctob(wint_t c) {
  return (c < 0x80) ? (int)c : EOF;
}

int mbsinit(const mbstate_t *ps) {
  (void)ps;
  return 1;
}

size_t mbrtowc(wchar_t *pwc, const char *s, size_t n, mbstate_t *ps) {
  (void)ps;
  if (!s) {
    return 0;
  }
  if (0 == n) {
    return (size_t)-2;
  }
  unsigned char c = (unsigned char)*s;
  if (c >= 0x80) {
    errno = EILSEQ;
    return (size_t)-1;
  }
  if (pwc) {
    *pwc = c;
  }
  return c ? 1 : 0;
}

size_t mbrlen(const char *s, size_t n, mbstate_t *ps) {
  return mbrtowc(NULL, s, n, ps);
}

size_t wcrtomb(char *s, wchar_t wc, mbstate_t *ps) {
  (void)ps;
  if (!s) {
    return 1;
  }
  if (wc < 0 || wc >= 0x80) {
    errno = EILSEQ;
    return (size_t)-1;
  }
  *s = (char)wc;
  return 1;
}

size_t mbsrtowcs(wchar_t *dst, const char **src, size_t len, mbstate_t *ps) {
  (void)ps;
  const char *s = *src;
  size_t i = 0;
  for (; !dst || i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c >= 0x80) {
      *src = s + i;
      errno = EILSEQ;
      return (size_t)-1;
    }
    if (dst) {
      dst[i] = c;
    }
    if (!c) {
      if (dst) {
        *src = NULL;
      }
      return i;
    }
  }
  *src = s + i;
  return i;
}

size_t wcsrtombs(char *dst, const wchar_t **src, size_t len, mbstate_t *ps) {
  (void)ps;
  const wchar_t *s = *src;
  size_t i = 0;
  for (; !dst || i < len; i++) {
    wchar_t c = s[i];
    if (c < 0 || c >= 0x80) {
      *src = s + i;
      errno = EILSEQ;
      return (size_t)-1;
    }
    if (dst) {
      dst[i] = (char)c;
    }
    if (!c) {
      if (dst) {
        *src = NULL;
      }
      return i;
    }
  }
  *src = s + i;
  return i;
}
