// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <time.h>

double difftime(time_t end, time_t start) {
  return (double)(end - start);
}
