// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

#include <syscall.h>
#include <syscalls.h>

void __cloexec_forget_all_except(const int *keep, u64 count);

err_t sa_close_all_except(const int *keep, u64 count) {
  __cloexec_forget_all_except(keep, count);
  return syscall(SYS_CLOSE_ALL_EXCEPT, (u64)keep, count, 0, 0, 0);
}
