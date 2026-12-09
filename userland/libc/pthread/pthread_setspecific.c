// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>

int pthread_setspecific(pthread_key_t key, const void *value) {
  pthread_t self = pthread_self();

  pthread_mutex_lock(&key->m);
  struct thread_key_entry *p = key->head;
  for (; p; p = p->next) {
    if (p->thread == self) {
      p->value = (void *)value;
      pthread_mutex_unlock(&key->m);
      return 0;
    }
  }

  struct thread_key_entry *entry = malloc(sizeof(struct thread_key_entry));
  if (!entry) {
    pthread_mutex_unlock(&key->m);
    return errno;
  }
  entry->value = (void *)value;
  entry->thread = self;
  entry->next = key->head;
  key->head = entry;
  pthread_mutex_unlock(&key->m);
  return 0;
}
