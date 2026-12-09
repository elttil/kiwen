// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>

int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize) {
  if (stacksize < PTHREAD_STACK_MIN || stacksize > SIZE_MAX / 4) {
    return EINVAL;
  }
  attr->stack_size = stacksize;
  return 0;
}
