// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <futex.h>
#include <syscall.h>
#include <syscalls.h>

err_t futex_wake(u32 *word, u64 count, u64 *out_woken) {
  return syscall(SYS_FUTEX_WAKE, (u64)word, count, (u64)out_woken, 0, 0);
}
