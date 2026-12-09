// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../atomic.h"
#include <errno.h>
#include <futex.h>
#include <pthread.h>

int pthread_mutex_unlock(pthread_mutex_t *mutex) {
  if (__INTERNAL_PTHREAD_MUTEX_RECURSIVE == mutex->type) {
    if (mutex->lockers > 0) {

      // https://pubs.opengroup.org/onlinepubs/9799919799/functions/pthread_mutex_lock.html
      // The mutex type is PTHREAD_MUTEX_ERRORCHECK or PTHREAD_MUTEX_RECURSIVE,
      // or the mutex is a robust mutex, and the current thread does not own the
      // mutex.
      if (mutex->owner_thread != pthread_self()) {
        return EPERM;
      }
      mutex->lockers--;
      return 0;
    }
    mutex->owner_thread = NULL;
  }
  a_store(&mutex->state, __INTERNAL_PTHREAD_MUTEX_STATE_UNLOCKED);
  u64 out;
  futex_wake((u32 *)&mutex->state, 1, &out);
  return 0;
}
