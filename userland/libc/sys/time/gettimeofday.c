// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/time.h>
#include <time.h>

// The real time when /ipc/clock answers, otherwise the time since boot.
int gettimeofday(struct timeval *tp, void *tzp) {
  (void)tzp;
  if (!tp) {
    errno = EINVAL;
    return -1;
  }
  struct timespec ts;
  if (0 != clock_gettime(CLOCK_REALTIME, &ts)) {
    return -1;
  }
  tp->tv_sec = ts.tv_sec;
  tp->tv_usec = (suseconds_t)(ts.tv_nsec / 1000);
  return 0;
}
