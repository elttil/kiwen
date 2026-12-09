// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LIBC_LOCK_H
#define LIBC_LOCK_H
#include <atomic.h>
#include <futex.h>

// libc's own locks. 0 is unlocked, 1 locked, 2 locked with possible waiters.
static inline void __lock(volatile int *l) {
  int c = a_cas(l, 0, 1);
  if (0 == c) {
    return;
  }
  if (2 != c) {
    c = a_swap(l, 2);
  }
  while (0 != c) {
    UNUSED(futex_wait((u32 *)l, 2, NULL));
    c = a_swap(l, 2);
  }
}

static inline void __unlock(volatile int *l) {
  if (2 == a_swap(l, 0)) {
    u64 woken;
    UNUSED(futex_wake((u32 *)l, 1, &woken));
  }
}

#endif // LIBC_LOCK_H
