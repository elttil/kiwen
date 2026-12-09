// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2025 Anton Kling <anton@kling.gg>
#include <ctype.h>

int isgraph(int c) {
  return (unsigned)c - 0x21 < 0x5e;
}
