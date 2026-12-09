// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2025 Anton Kling <anton@kling.gg>
#include <ctype.h>

int iscntrl(int c) {
  return (unsigned)c < 0x20 || c == 0x7f;
}
