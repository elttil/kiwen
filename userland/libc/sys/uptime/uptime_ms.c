// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/uptime.h>

err_t sa_uptime_ms(u64 *out_ms) {
  struct timespec ts;
  err_t e = sa_uptime(&ts);
  if (ERROR_SUCCESS == e) {
    *out_ms = (u64)ts.tv_sec * 1000 + (u64)ts.tv_nsec / 1000000;
  }
  return e;
}

u64 uptime_ms(void) {
  u64 ms = 0;
  sa_uptime_ms(&ms);
  return ms;
}
