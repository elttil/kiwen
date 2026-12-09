// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2025 Anton Kling <anton@kling.gg>
#include <ctype.h>

int isupper(int c) {
  return (c >= 'A' && c <= 'Z');
}
