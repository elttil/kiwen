// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <signal.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_sigaction(int signo, int enable) {
  return syscall(SYS_SIGACTION, (u64)signo, (u64)enable, 0, 0, 0);
}
