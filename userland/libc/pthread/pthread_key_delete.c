// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>
#include <stdlib.h>

int pthread_key_delete(pthread_key_t key) {
  pthread_mutex_lock(&key->m);

  struct thread_key_entry *p = key->head;
  for (; p;) {
    if (key->destructor) {
      key->destructor(p->value);
    }

    struct thread_key_entry *n = p->next;
    free(p);
    p = n;
  }

  pthread_mutex_unlock(&key->m);
  free(key);
  return 0;
}
