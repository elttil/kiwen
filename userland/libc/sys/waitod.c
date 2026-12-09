// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <sys/wait.h>
#include <syscall.h>
#include <syscalls.h>

err_t waitod(int od, uint8_t *error_code, pid_t *pid) {
  err_t err;
  // ERROR_RESTART: a handler ran mid-wait and nothing was reaped.
  while (ERROR_RESTART == (err = syscall(SYS_WAITOD, (u64)od, (u64)error_code,
                                         (u64)pid, 0, 0))) {
  }
  return err;
}

err_t waitod_nohang(int od, uint8_t *error_code, pid_t *pid) {
  return syscall(SYS_WAITOD, (u64)od, (u64)error_code, (u64)pid, WAITOD_NOHANG,
                 0);
}
