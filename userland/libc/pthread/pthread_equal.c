// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>

int pthread_equal(pthread_t t1, pthread_t t2) {
  return t1 == t2;
}
