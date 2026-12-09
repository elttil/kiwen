// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>

int pthread_mutex_init(pthread_mutex_t *mutex,
                       const pthread_mutexattr_t *mutexattr) {
  *mutex = __PTHREAD_MUTEX_CREATE(mutexattr ? mutexattr->type
                                            : PTHREAD_MUTEX_DEFAULT);
  return 0;
}
