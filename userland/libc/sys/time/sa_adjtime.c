// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <sys/time.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_adjtime(int od, struct timespec *delta) {
  return syscall(SYS_ADJTIME, (u64)od, (u64)delta, 0, 0, 0);
}
