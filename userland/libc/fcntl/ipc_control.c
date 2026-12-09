// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdarg.h>
#include <sys/ipc_control.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>

int ipc_control(int fd, int cmd, ...) {
  if (IPC_CONTROL_GETFL == cmd) {
    int flags;
    err_t err = (err_t)syscall(SYS_IPC_CONTROL, fd, cmd, (u64)&flags, 0, 0);
    if (ERROR_SUCCESS != err) {
      errno = error_to_errno(err);
      return -1;
    }
    return flags;
  }

  u64 arg = 0;
  if (IPC_CONTROL_SETFL == cmd) {
    va_list ap;
    va_start(ap, cmd);
    arg = (u64)va_arg(ap, int);
    va_end(ap);
  } else if (IPC_CONTROL_SET_TIMEOUT == cmd) {
    va_list ap;
    va_start(ap, cmd);
    arg = (u64)va_arg(ap, const struct timespec *);
    va_end(ap);
  }
  err_t err = (err_t)syscall(SYS_IPC_CONTROL, fd, cmd, arg, 0, 0);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return 0;
}
