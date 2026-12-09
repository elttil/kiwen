// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../atomic.h"
#include <error.h>
#include <futex.h>
#include <pthread.h>
#include <stdint.h>

int pthread_once(pthread_once_t *control, void (*init)(void)) {
  if (__INTERNAL_PTHREAD_ONCE_DONE ==
      __atomic_load_n(control, __ATOMIC_ACQUIRE)) {
    return 0;
  }
  for (;;) {
    int state = a_cas(control, __INTERNAL_PTHREAD_ONCE_FIRST,
                      __INTERNAL_PTHREAD_ONCE_RUNNING);
    if (__INTERNAL_PTHREAD_ONCE_DONE == state) {
      return 0;
    }
    if (__INTERNAL_PTHREAD_ONCE_FIRST == state) {
      init();
      a_store(control, __INTERNAL_PTHREAD_ONCE_DONE);
      u64 woken;
      UNUSED(futex_wake((u32 *)control, UINT64_MAX, &woken));
      return 0;
    }
    futex_wait((u32 *)control, __INTERNAL_PTHREAD_ONCE_RUNNING, NULL);
  }
}
