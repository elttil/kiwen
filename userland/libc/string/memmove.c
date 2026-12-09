// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <string.h>

// copy bytes in memory with overlapping areas
// https://pubs.opengroup.org/onlinepubs/9699919799/functions/memmove.html
void *memmove(void *s1, const void *s2, size_t n) {
  unsigned char *d = s1;
  const unsigned char *s = s2;
  if (d == s || 0 == n) {
    return s1;
  }
  if (d >= s + n || d + n <= s) {
    return memcpy(s1, s2, n);
  }
  if (d < s) {
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return s1;
  }
  d += n - 1;
  s += n - 1;
  __asm__ volatile("std\n\trep movsb\n\tcld"
                   : "+D"(d), "+S"(s), "+c"(n)
                   :
                   : "memory");
  return s1;
}
