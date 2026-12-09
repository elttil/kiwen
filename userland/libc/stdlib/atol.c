// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

long atol(const char *nptr) {
  return strtol(nptr, (char **)NULL, 10);
}
