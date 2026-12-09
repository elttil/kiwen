// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

err_t sa_process_set_name(const char *name, u64 length) {
  return sa_process_set_name_from(sa_default_allocator(), name, length);
}

err_t sa_process_set_name_from(int allocator, const char *name, u64 length) {
  return syscall(SYS_PROCESS_SET_NAME, (u64)name, length, (u64)(i64)allocator,
                 0, 0);
}
