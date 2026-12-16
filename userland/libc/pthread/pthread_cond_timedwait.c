// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "abstime.h"
#include <errno.h>
#include <error.h>
#include <futex.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#define ARBITRARY_WAIT_SEC 5

int pthread_cond_timedwait(pthread_cond_t *restrict cond,
                           pthread_mutex_t *restrict mutex,
                           const struct timespec *restrict abstime) {
  struct timespec relative;
  if (abstime) {
    int rc = __internal_abstime_to_relative(abstime, &relative);
    if (0 != rc) {
      return rc;
    }
  }

  struct __internal_cond_entry node;
  node.barrier = 1;
  node.prev = NULL;
  node.next = NULL;

  // Queued before `mutex` is released, or a signal sent in between is lost.
  pthread_mutex_lock(&cond->m);
  node.prev = cond->tail;
  if (cond->tail) {
    cond->tail->next = &node;
  } else {
    cond->head = &node;
  }
  cond->tail = &node;
  pthread_mutex_unlock(&cond->m);

  if (mutex) {
    pthread_mutex_unlock(mutex);
  }

  if (abstime) {
    do {
      // TODO: Check if we really should be discarding the volatile here.
      futex_wait((u32 *)&node.barrier, 1, &relative);
    } while (1 == node.barrier &&
             !(relative.tv_sec == 0 && relative.tv_nsec == 0));
  } else {
    do {
      futex_wait((u32 *)&node.barrier, 1,
                 &(struct timespec){.tv_sec = ARBITRARY_WAIT_SEC});
    } while (1 == node.barrier);
  }

  pthread_mutex_lock(&cond->m);

  // Still linked: nothing woke us, so the deadline passed.
  bool timed_out = (1 == node.barrier);

  // barrier is still 1 only while the node is linked; signal and broadcast
  // unlink before clearing it, so the waiter must not unlink again.
  if (1 == node.barrier) {
    if (node.prev) {
      sa_assert_check(node.prev->next == &node);
      node.prev->next = node.next;
    } else {
      sa_assert_check(&node == cond->head);
      cond->head = node.next;
    }
    if (node.next) {
      sa_assert_check(node.next->prev == &node);
      node.next->prev = node.prev;
    } else {
      sa_assert_check(&node == cond->tail);
      cond->tail = node.prev;
    }
  }

  pthread_mutex_unlock(&cond->m);

  if (mutex) {
    pthread_mutex_lock(mutex);
  }
  if (timed_out) {
    return ETIMEDOUT;
  }
  return 0;
}
