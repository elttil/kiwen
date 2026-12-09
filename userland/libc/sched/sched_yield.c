// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sched.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>

int sched_yield(void) {
  struct timespec zero = {0};
  (void)syscall(SYS_SLEEP, (u64)&zero, 0, 0, 0, 0);
  return 0;
}
