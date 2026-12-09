// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>

int pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
  __pthread_key_t *n = malloc(sizeof(__pthread_key_t));
  if (!n) {
    return errno;
  }
  *key = n;
  n->head = NULL;
  n->destructor = destructor;
  n->m = PTHREAD_MUTEX_INITIALIZER;
  return 0;
}
