// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

long long llabs(long long i) {
  return (i < 0) ? -i : i;
}
