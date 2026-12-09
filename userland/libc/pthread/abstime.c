// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "abstime.h"
#include <errno.h>

#define NS_PER_SEC 1000000000L

int __internal_abstime_to_relative(const struct timespec *abstime,
                                   struct timespec *relative) {
  if (abstime->tv_nsec < 0 || abstime->tv_nsec >= NS_PER_SEC) {
    return EINVAL;
  }
  struct timespec now;
  if (0 != clock_gettime(CLOCK_REALTIME, &now)) {
    return errno;
  }
  if (abstime->tv_sec < now.tv_sec ||
      (abstime->tv_sec == now.tv_sec && abstime->tv_nsec <= now.tv_nsec)) {
    *relative = (struct timespec){0};
    return 0;
  }
  relative->tv_sec = abstime->tv_sec - now.tv_sec;
  relative->tv_nsec = abstime->tv_nsec - now.tv_nsec;
  if (relative->tv_nsec < 0) {
    relative->tv_nsec += NS_PER_SEC;
    relative->tv_sec--;
  }
  return 0;
}
