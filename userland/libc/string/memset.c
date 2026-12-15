// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/
void *memset(void *s, int c, size_t n) {
  void *p = s;
  uint64_t pattern = (uint64_t)(unsigned char)c * 0x0101010101010101ULL;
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
