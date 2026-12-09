// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <signal.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_signal_dispatch(sa_dispatch_t dispatch) {
  return syscall(SYS_SIGNAL_DISPATCH, (u64)dispatch, 0, 0, 0, 0);
}
