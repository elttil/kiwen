// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/ispunct.html
int ispunct(int c) {
  return isgraph(c) && !isalnum(c);
}
