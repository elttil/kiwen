// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

double atof(const char *str) {
  return strtod(str, (char **)NULL);
}
