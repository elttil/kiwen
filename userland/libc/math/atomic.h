// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef MATH_ATOMIC_H
#define MATH_ATOMIC_H

// Not musl's src/internal/atomic.h, and not atomics at all. musl's
// fma.c is the only file under src/math that includes "atomic.h", and
// the only thing it wants from it is a_clz_64. Providing just that,
// here, keeps the port from needing a file outside src/math.
static inline int a_clz_64(unsigned long long x) {
  return x ? __builtin_clzll(x) : 64;
}

#endif // MATH_ATOMIC_H
