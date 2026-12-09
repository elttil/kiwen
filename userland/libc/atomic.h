// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LIBC_ATOMIC_H
#define LIBC_ATOMIC_H
#include <stdint.h>

static inline int a_cas(volatile int *p, int t, int s) {
  __atomic_compare_exchange_n(p, &t, s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  return t;
}

static inline int a_swap(volatile int *p, int v) {
  return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
}

static inline int a_fetch_add(volatile int *p, int v) {
  return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}

static inline uint64_t a_fetch_and_64(volatile uint64_t *p, uint64_t v) {
  return __atomic_fetch_and(p, v, __ATOMIC_SEQ_CST);
}

static inline uint64_t a_fetch_or_64(volatile uint64_t *p, uint64_t v) {
  return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST);
}

static inline void a_store(volatile int *p, int v) {
  __atomic_store_n(p, v, __ATOMIC_SEQ_CST);
}

static inline void a_barrier(void) {
  __atomic_thread_fence(__ATOMIC_ACQ_REL);
}

static inline void a_spin(void) {
  __builtin_ia32_pause();
}

#endif // LIBC_ATOMIC_H
