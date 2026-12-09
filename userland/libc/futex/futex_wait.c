// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <futex.h>
#include <syscall.h>
#include <syscalls.h>

err_t futex_wait(u32 *word, u32 expected, struct timespec *timeout) {
  return syscall(SYS_FUTEX_WAIT, (u64)word, expected, (u64)timeout, 0, 0);
}
