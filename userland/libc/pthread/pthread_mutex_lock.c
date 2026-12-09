// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <futex.h>
#include <pthread.h>
#include <stdio.h>

int pthread_mutex_lock(pthread_mutex_t *mutex) {
  for (;;) {
    int rc = pthread_mutex_trylock(mutex);
    if (0 == rc) {
      return 0;
    }
    if (EBUSY != rc) {
      return rc;
    }
    futex_wait((u32 *)&mutex->state, __INTERNAL_PTHREAD_MUTEX_STATE_LOCKED,
               &(struct timespec){.tv_sec = 10});
  }
  return 0;
}
