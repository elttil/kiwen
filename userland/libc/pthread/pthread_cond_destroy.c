// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>

int pthread_cond_destroy(pthread_cond_t *cond) {
  (void)cond;
  return 0;
}
