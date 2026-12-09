// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

int abs(int i) {
  return (i < 0) ? (-i) : (i);
}
