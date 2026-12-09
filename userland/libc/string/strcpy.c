// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <string.h>

char *strcpy(char *dest, const char *src) {
  char *d = dest;
  for (; (*d = *src); d++, src++)
    ;
  return dest;
}
