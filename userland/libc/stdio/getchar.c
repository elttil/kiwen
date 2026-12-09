// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

// The getchar() function shall be equivalent to getc(stdin).
int getchar(void) {
  return fgetc(stdin);
}
