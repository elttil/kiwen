// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/uptime.h>
#include <time.h>

// Every clock id is time since boot: there is no real-time clock.
int clock_gettime(clockid_t clock_id, struct timespec *tp) {
  (void)clock_id;
  if (!tp) {
    errno = EINVAL;
    return -1;
  }
  err_t e = sa_uptime(tp);
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  return 0;
}
