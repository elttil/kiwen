// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "abstime.h"
#include <errno.h>
#include <futex.h>
#include <pthread.h>
#include <stdbool.h>

int pthread_mutex_timedlock(pthread_mutex_t *restrict mutex,
                            const struct timespec *restrict abstime) {
  struct timespec relative;
  bool set = false;
  for (;;) {
    int rc = pthread_mutex_trylock(mutex);
    if (0 == rc) {
      return 0;
    }
    if (EBUSY != rc) {
      return rc;
    }
    if (!set) {
      if (0 != (rc = __internal_abstime_to_relative(abstime, &relative))) {
        return rc;
      }
      set = true;
    } else if (relative.tv_sec == 0 && relative.tv_nsec == 0) {
      return ETIMEDOUT;
    }
    futex_wait((u32 *)&mutex->state, __INTERNAL_PTHREAD_MUTEX_STATE_LOCKED,
               &relative);
  }
}
