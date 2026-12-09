// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <syscall.h>
#include <syscalls.h>
#include <time.h>
#include <unistd.h>

// Nothing interrupts a sleep here: the remainder a signal leaves is slept too.
int nanosleep(const struct timespec *req, struct timespec *rem) {
  if (req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
    errno = EINVAL;
    return -1;
  }
  struct timespec left = *req;
  while (0 != left.tv_sec || 0 != left.tv_nsec) {
    err_t e = (err_t)syscall(SYS_SLEEP, (u64)&left, 0, 0, 0, 0);
    if (ERROR_SUCCESS != e) {
      errno = error_to_errno(e);
      return -1;
    }
  }
  if (rem) {
    rem->tv_sec = 0;
    rem->tv_nsec = 0;
  }
  return 0;
}
