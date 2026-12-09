// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025 Anton Kling <anton@kling.gg>
#ifndef MATH_H
#define MATH_H
#include <typedefs.h>

static inline u32 min(u32 a, u32 b) {
  return a < b ? a : b;
}
#endif // MATH_H
