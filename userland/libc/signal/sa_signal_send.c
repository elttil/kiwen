// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <signal.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_signal_send(int process, int signo) {
  return syscall(SYS_SIGNAL_SEND, (u64)process, (u64)signo, 0, 0, 0);
}
