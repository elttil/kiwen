// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2025 Anton Kling <anton@kling.gg>
#include <ctype.h>

int islower(int c) {
  return (c >= 'a' && c <= 'z');
}
