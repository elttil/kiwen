// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>

// Only the "C" locale exists, where collation is byte order.
int strcoll(const char *s1, const char *s2) {
  return strcmp(s1, s2);
}
