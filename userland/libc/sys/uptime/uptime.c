// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/uptime.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_uptime(struct timespec *out) {
  return syscall(SYS_UPTIME, (u64)out, 0, 0, 0, 0);
}
