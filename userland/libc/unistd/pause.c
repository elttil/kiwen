// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>
#include <unistd.h>

int pause(void) {
  for (;;) {
    struct timespec left = {.tv_sec = 1L << 30};
    err_t e = (err_t)syscall(SYS_SLEEP, (u64)&left, 0, 0, 0, 0);
    if (ERROR_SUCCESS != e) {
      errno = error_to_errno(e);
      return -1;
    }
    if (0 != left.tv_sec || 0 != left.tv_nsec) {
      errno = EINTR;
      return -1;
    }
  }
}
