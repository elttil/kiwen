// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <string.h>

void *memcpy(void *dest, const void *src, size_t n) {
  void *d = dest;
  size_t words = n / 8;
  size_t bytes = n % 8;
  __asm__ volatile("rep movsq" : "+D"(d), "+S"(src), "+c"(words) : : "memory");
  __asm__ volatile("rep movsb" : "+D"(d), "+S"(src), "+c"(bytes) : : "memory");
  return dest;
}
