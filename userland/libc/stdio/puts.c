// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2025 Anton Kling <anton@kling.gg>
#include <stdio.h>

int puts(const char *s) {
  int rc = printf("%s\n", s);
  return rc;
}
