// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef STDIO_VFPRINTF_H
#define STDIO_VFPRINTF_H
#include <stddef.h>
#include <stdio.h>
#include <string.h>

enum {
  FLAG_LEFT = 1 << 0,  // '-'
  FLAG_PLUS = 1 << 1,  // '+'
  FLAG_SPACE = 1 << 2, // ' '
  FLAG_ALT = 1 << 3,   // '#'
  FLAG_ZERO = 1 << 4,  // '0'
};

static inline void emit(FILE *f, const char *s, size_t n, int *rc) {
  if (0 == n) {
    return;
  }
  f->write(f, (const unsigned char *)s, n);
  *rc += (int)n;
}

static inline void pad(FILE *f, char c, int n, int *rc) {
  char buf[32];
  memset(buf, c, sizeof(buf));
  while (n > 0) {
    int chunk = (n > (int)sizeof(buf)) ? (int)sizeof(buf) : n;
    emit(f, buf, (size_t)chunk, rc);
    n -= chunk;
  }
}

void __fmt_fp(FILE *f, long double y, int w, int p, int fl, int t, int *rc);
#endif
