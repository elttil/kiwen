// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <typedefs.h>

size_t strlen(const char *s) {
  const char *o = s;
  for (; *s; s++)
    ;
  return (size_t)(s - o);
}

int strcmp(const char *s1, const char *s2) {
  const unsigned char *a = (const unsigned char *)s1;
  const unsigned char *b = (const unsigned char *)s2;
  for (; *a && *a == *b; a++, b++)
    ;
  return *a - *b;
}

int strncmp(const char *s1, const char *s2, size_t n) {
  const unsigned char *a = (const unsigned char *)s1;
  const unsigned char *b = (const unsigned char *)s2;
  for (; n > 0; n--, a++, b++) {
    if (*a != *b || !*a) {
      return *a - *b;
    }
  }
  return 0;
}

void *memcpy(void *dest, const void *src, size_t n) {
  void *d = dest;
  size_t words = n / 8;
  size_t bytes = n % 8;
  __asm__ volatile("rep movsq" : "+D"(d), "+S"(src), "+c"(words) : : "memory");
  __asm__ volatile("rep movsb" : "+D"(d), "+S"(src), "+c"(bytes) : : "memory");
  return dest;
}

void *memset(void *s, int c, size_t n) {
  void *p = s;
  u64 pattern = (u64)(unsigned char)c * 0x0101010101010101ULL;
  size_t words = n / 8;
  size_t bytes = n % 8;
  __asm__ volatile("rep stosq"
                   : "+D"(p), "+c"(words)
                   : "a"(pattern)
                   : "memory");
  __asm__ volatile("rep stosb"
                   : "+D"(p), "+c"(bytes)
                   : "a"(pattern)
                   : "memory");
  return s;
}

int memcmp(const void *s1, const void *s2, size_t n) {
  const unsigned char *a = s1;
  const unsigned char *b = s2;
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i]) {
      return a[i] - b[i];
    }
  }
  return 0;
}

void *memmove(void *s1, const void *s2, size_t n) {
  unsigned char *d = s1;
  const unsigned char *s = s2;
  if (d < s) {
    for (size_t i = 0; i < n; i++) {
      d[i] = s[i];
    }
  } else {
    for (size_t i = n; i > 0; i--) {
      d[i - 1] = s[i - 1];
    }
  }
  return s1;
}
