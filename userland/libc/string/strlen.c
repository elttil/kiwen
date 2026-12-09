// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2025 Anton Kling <anton@kling.gg>
#include <string.h>

size_t strlen(const char *s) {
  const char *d = s;
  for (; *s; s++)
    ;
  return s - d;
}
