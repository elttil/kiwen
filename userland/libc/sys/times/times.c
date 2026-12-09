// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/times.h>
#include <sys/uptime.h>
#include <unistd.h>

// TODO: FIXME: STUB
clock_t times(struct tms *buf) {
  *buf = (struct tms){0};
  return (clock_t)(uptime_ms() * (u64)sysconf(_SC_CLK_TCK) / 1000);
}
