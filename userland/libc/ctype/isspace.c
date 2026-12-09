// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2025 Anton Kling <anton@kling.gg>
#include <ctype.h>

int isspace(int c) {
  return c == ' ' || (unsigned)c - '\t' < 5;
}
