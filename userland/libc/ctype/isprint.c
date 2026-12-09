// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>

int isprint(int c) {
  return (unsigned)c - 0x20 < 0x5f;
}
