// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/time.h>
#include <sys/uptime.h>
#include <time.h>

// Time since boot: there is no real-time clock.
int gettimeofday(struct timeval *tp, void *tzp) {
  (void)tzp;
  if (!tp) {
    errno = EINVAL;
    return -1;
  }
  struct timespec ts;
  err_t e = sa_uptime(&ts);
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  tp->tv_sec = ts.tv_sec;
  tp->tv_usec = (suseconds_t)(ts.tv_nsec / 1000);
  return 0;
}
