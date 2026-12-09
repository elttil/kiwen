// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>

int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type) {
  if (PTHREAD_MUTEX_NORMAL != type && PTHREAD_MUTEX_RECURSIVE != type) {
    return EINVAL;
  }
  attr->type = type;
  return 0;
}
