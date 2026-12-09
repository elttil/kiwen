// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <stdlib.h>
#include <syscall.h>
#include <syscalls.h>

void __atexit_run(void);

void exit(int status) {
  __atexit_run();
  // SYS_EXIT does not return, so buffered output has to leave first.
  (void)__stdio_flush_all();
  (void)syscall(SYS_EXIT, (u64)status, 0, 0, 0, 0);
}
