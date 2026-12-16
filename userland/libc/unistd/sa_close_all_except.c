// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

#include <syscall.h>
#include <syscalls.h>

void __cloexec_forget_all_except(const int *keep, u64 count);
void __fs_buffer_forget_all(void);

err_t sa_close_all_except(const int *keep, u64 count) {
  // Every buffer's memory is an od of libc's own, which this closes.
  __fs_buffer_forget_all();
  __cloexec_forget_all_except(keep, count);
  return syscall(SYS_CLOSE_ALL_EXCEPT, (u64)keep, count, 0, 0, 0);
}
