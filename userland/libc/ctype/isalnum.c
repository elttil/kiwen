// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>

int isalnum(int c) {
  return isalpha(c) || isdigit(c);
}
