// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

__attribute__((noreturn)) void _exit(int status) {
  syscall(SYS_EXIT, (u64)status, 0, 0, 0, 0);
  __builtin_unreachable();
}
