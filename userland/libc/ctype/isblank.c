// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2025 Anton Kling <anton@kling.gg>
#include <ctype.h>

int isblank(int c) {
  return (c == ' ' || c == '\t');
}
