// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef MATH_ATOMIC_H
#define MATH_ATOMIC_H

// The one helper musl/math/fma.c includes "atomic.h" for.
static inline int a_clz_64(unsigned long long x) {
  return x ? __builtin_clzll(x) : 64;
}

#endif // MATH_ATOMIC_H
