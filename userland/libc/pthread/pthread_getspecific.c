// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>

void *pthread_getspecific(pthread_key_t key) {
  pthread_mutex_lock(&key->m);
  struct thread_key_entry *p = key->head;
  pthread_t self = pthread_self();
  for (; p; p = p->next) {
    if (p->thread == self) {
      pthread_mutex_unlock(&key->m);
      return p->value;
    }
  }
  pthread_mutex_unlock(&key->m);
  return NULL;
}
