// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <limits.h>
#include <unistd.h>

#ifndef NZERO
#define NZERO 20
#endif

int nice(int incr) {
  static int value;
  if (incr > 2 * NZERO) {
    incr = 2 * NZERO;
  } else if (incr < -2 * NZERO) {
    incr = -2 * NZERO;
  }
  value += incr;
  if (value > NZERO - 1) {
    value = NZERO - 1;
  } else if (value < -NZERO) {
    value = -NZERO;
  }
  return value;
}
