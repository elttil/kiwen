// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <wchar.h>

size_t wcslen(const wchar_t *s) {
  size_t n = 0;
  for (; s[n]; n++)
    ;
  return n;
}

int wcscmp(const wchar_t *a, const wchar_t *b) {
  for (; *a && *a == *b; a++, b++)
    ;
  return (*a > *b) - (*a < *b);
}

int wcsncmp(const wchar_t *a, const wchar_t *b, size_t n) {
  for (; n > 0; n--, a++, b++) {
    if (*a != *b || !*a) {
      return (*a > *b) - (*a < *b);
    }
  }
  return 0;
}

wchar_t *wcscpy(wchar_t *dst, const wchar_t *src) {
  wchar_t *d = dst;
  while ((*d++ = *src++))
    ;
  return dst;
}

wchar_t *wcsncpy(wchar_t *dst, const wchar_t *src, size_t n) {
  size_t i = 0;
  for (; i < n && src[i]; i++) {
    dst[i] = src[i];
  }
  for (; i < n; i++) {
    dst[i] = 0;
  }
  return dst;
}

wchar_t *wcschr(const wchar_t *s, wchar_t c) {
  for (;; s++) {
    if (*s == c) {
      return (wchar_t *)s;
    }
    if (!*s) {
      return NULL;
    }
  }
}

wchar_t *wcsrchr(const wchar_t *s, wchar_t c) {
  const wchar_t *found = NULL;
  for (;; s++) {
    if (*s == c) {
      found = s;
    }
    if (!*s) {
      return (wchar_t *)found;
    }
  }
}

wchar_t *wmemcpy(wchar_t *dst, const wchar_t *src, size_t n) {
  for (size_t i = 0; i < n; i++) {
    dst[i] = src[i];
  }
  return dst;
}

wchar_t *wmemmove(wchar_t *dst, const wchar_t *src, size_t n) {
  if (dst < src) {
    return wmemcpy(dst, src, n);
  }
  for (size_t i = n; i > 0; i--) {
    dst[i - 1] = src[i - 1];
  }
  return dst;
}

wchar_t *wmemset(wchar_t *dst, wchar_t c, size_t n) {
  for (size_t i = 0; i < n; i++) {
    dst[i] = c;
  }
  return dst;
}

int wmemcmp(const wchar_t *a, const wchar_t *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i]) {
      return (a[i] > b[i]) - (a[i] < b[i]);
    }
  }
  return 0;
}

wchar_t *wmemchr(const wchar_t *s, wchar_t c, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (s[i] == c) {
      return (wchar_t *)&s[i];
    }
  }
  return NULL;
}

wchar_t *wcscat(wchar_t *dst, const wchar_t *src) {
  wcscpy(dst + wcslen(dst), src);
  return dst;
}

static bool wcs_has(const wchar_t *set, wchar_t c) {
  for (; *set; set++) {
    if (*set == c) {
      return true;
    }
  }
  return false;
}

wchar_t *wcstok(wchar_t *s, const wchar_t *delim, wchar_t **saveptr) {
  if (!s) {
    s = *saveptr;
  }
  while (*s && wcs_has(delim, *s)) {
    s++;
  }
  if (!*s) {
    *saveptr = s;
    return NULL;
  }
  wchar_t *token = s;
  while (*s && !wcs_has(delim, *s)) {
    s++;
  }
  if (*s) {
    *s++ = L'\0';
  }
  *saveptr = s;
  return token;
}

long wcstol(const wchar_t *s, wchar_t **end, int base) {
  const wchar_t *p = s;
  while (L' ' == *p || (*p >= L'\t' && *p <= L'\r')) {
    p++;
  }
  bool negative = false;
  if (L'-' == *p || L'+' == *p) {
    negative = L'-' == *p++;
  }
  const wchar_t *after_zero = NULL;
  if ((0 == base || 16 == base) && L'0' == p[0] &&
      (L'x' == p[1] || L'X' == p[1])) {
    after_zero = p + 1;
    p += 2;
    base = 16;
  } else if (0 == base) {
    base = L'0' == *p ? 8 : 10;
  }
  unsigned long limit = negative ? (unsigned long)LONG_MAX + 1 : LONG_MAX;
  unsigned long value = 0;
  bool any = false;
  bool overflow = false;
  for (;; p++) {
    int digit;
    if (*p >= L'0' && *p <= L'9') {
      digit = *p - L'0';
    } else if (*p >= L'a' && *p <= L'z') {
      digit = *p - L'a' + 10;
    } else if (*p >= L'A' && *p <= L'Z') {
      digit = *p - L'A' + 10;
    } else {
      break;
    }
    if (digit >= base) {
      break;
    }
    any = true;
    if (value > (limit - (unsigned long)digit) / (unsigned long)base) {
      overflow = true;
    } else {
      value = value * (unsigned long)base + (unsigned long)digit;
    }
  }
  if (end) {
    *end = (wchar_t *)(any ? p : after_zero ? after_zero : s);
  }
  if (overflow) {
    errno = ERANGE;
    return negative ? LONG_MIN : LONG_MAX;
  }
  return negative ? (long)(0 - value) : (long)value;
}
