// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <atomic.h>
#include <errno.h>
#include <pthread.h>

int pthread_detach(pthread_t thread) {
  int prev = a_cas(&thread->detach_state, __INTERNAL_PTHREAD_JOINABLE,
                   __INTERNAL_PTHREAD_DETACHED);
  if (__INTERNAL_PTHREAD_JOINABLE == prev) {
    return 0;
  }
  if (__INTERNAL_PTHREAD_DETACHED == prev) {
    return EINVAL;
  }
  // Already exiting as joinable, so it will not free itself.
  return pthread_join(thread, NULL);
}
