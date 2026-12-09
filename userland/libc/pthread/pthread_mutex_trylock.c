// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../atomic.h"
#include <errno.h>
#include <pthread.h>

int pthread_mutex_trylock(pthread_mutex_t *mutex) {
  if (__INTERNAL_PTHREAD_MUTEX_STATE_UNLOCKED !=
      a_cas(&mutex->state, __INTERNAL_PTHREAD_MUTEX_STATE_UNLOCKED,
            __INTERNAL_PTHREAD_MUTEX_STATE_LOCKED)) {
    if (__INTERNAL_PTHREAD_MUTEX_RECURSIVE == mutex->type &&
        mutex->owner_thread == pthread_self()) {
      mutex->lockers++;
      return 0;
    }
    return EBUSY;
  }
  mutex->owner_thread = pthread_self();
  return 0;
}
