// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <futex.h>
#include <pthread.h>
#include <stddef.h>

int pthread_cond_signal(pthread_cond_t *cond) {
  if (!cond->head) {
    return 0;
  }

  pthread_mutex_lock(&cond->m);
  struct __internal_cond_entry *p = cond->head;

  if (!p) {
    goto cond_exit;
  }

  p->barrier = 0;
  uint64_t woken;
  futex_wake((uint32_t *)&p->barrier, 1, &woken);

  if (cond->tail == cond->head) {
    cond->tail = NULL;
  }
  cond->head = p->next;
  if (cond->head) {
    cond->head->prev = NULL;
  }

cond_exit:
  pthread_mutex_unlock(&cond->m);
  return 0;
}
