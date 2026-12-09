// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025 Anton Kling <anton@kling.gg>
#include <ctype.h>

int isdigit(int c) {
  return ('0' <= c && c <= '9');
}
