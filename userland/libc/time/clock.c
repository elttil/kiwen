// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/uptime.h>
#include <time.h>

// Time since boot, not processor time: the kernel keeps no per-process CPU
// accounting.
clock_t clock(void) {
  return (clock_t)(uptime_ms() * (CLOCKS_PER_SEC / 1000));
}
