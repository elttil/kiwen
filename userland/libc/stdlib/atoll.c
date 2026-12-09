// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

long long atoll(const char *nptr) {
  return strtoll(nptr, (char **)NULL, 10);
}
