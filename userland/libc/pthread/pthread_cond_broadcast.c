// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <futex.h>
#include <pthread.h>
#include <stddef.h>

int pthread_cond_broadcast(pthread_cond_t *cond) {
  pthread_mutex_lock(&cond->m);
  struct __internal_cond_entry *p = cond->head;
  for (; p;) {
    p->barrier = 0;
    uint64_t out;
    futex_wake((uint32_t *)&p->barrier, 1, &out);

    p->prev = NULL;
    struct __internal_cond_entry *m = p->next;
    p->next = NULL;
    p = m;
  }
  cond->head = NULL;
  cond->tail = NULL;
  pthread_mutex_unlock(&cond->m);
  return 0;
}
