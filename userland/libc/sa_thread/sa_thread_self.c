// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <sathread.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_thread_self(int *od, u64 *tid) {
  return syscall(SYS_THREAD_SELF, sa_default_allocator(), (u64)od, (u64)tid, 0,
                 0);
}
