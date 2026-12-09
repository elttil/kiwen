// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

err_t sa_process_pid(int process, u64 *out_pid) {
  return syscall(SYS_PROCESS_PID, (u64)(i64)process, (u64)out_pid, 0, 0, 0);
}

pid_t getpid(void) {
  u64 pid;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_process_pid(OD_SELF, &pid))) {
    errno = error_to_errno(e);
    return -1;
  }
  return (pid_t)pid;
}
