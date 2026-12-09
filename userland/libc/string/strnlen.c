// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2025 Anton Kling <anton@kling.gg>
#include <string.h>

size_t strnlen(const char *s, size_t maxlen) {
  size_t i;
  for (i = 0; i < maxlen; i++) {
    if (s[i] == 0) {
      break;
    }
  }
  return i;
}
