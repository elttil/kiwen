// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <syscall.h>
#include <syscalls.h>

void sa_sigreturn(void *frame) {
  syscall(SYS_SIGRETURN, (u64)frame, 0, 0, 0, 0);
  // The syscall above returns to the code the signal interrupted, not
  // to here. Reaching this means the kernel refused the frame.
  for (;;) {
  }
}
