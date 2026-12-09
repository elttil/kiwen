// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef ATOMIC_H
#define ATOMIC_H
#include <stdbool.h>
#include <typedefs.h>

static inline void atomic_fence(void) {
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

static inline u32 atomic_fetch_add_u32(volatile u32 *ptr, u32 val) {
  return __atomic_fetch_add(ptr, val, __ATOMIC_SEQ_CST);
}

static inline u64 atomic_fetch_add_u64(volatile u64 *ptr, u64 val) {
  return __atomic_fetch_add(ptr, val, __ATOMIC_SEQ_CST);
}

static inline u64 atomic_fetch_sub_u64(volatile u64 *ptr, u64 val) {
  return __atomic_fetch_sub(ptr, val, __ATOMIC_SEQ_CST);
}

static inline bool atomic_compare_exchange_u64(volatile u64 *ptr, u64 *expected,
                                               u64 desired) {
  return __atomic_compare_exchange_n(ptr, expected, desired, false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static inline u64 atomic_load_u64(const volatile u64 *ptr) {
  return __atomic_load_n(ptr, __ATOMIC_SEQ_CST);
}

static inline void atomic_store_u64(volatile u64 *ptr, u64 val) {
  __atomic_store_n(ptr, val, __ATOMIC_SEQ_CST);
}

static inline u32 atomic_fetch_sub_u32(volatile u32 *ptr, u32 val) {
  return __atomic_fetch_sub(ptr, val, __ATOMIC_SEQ_CST);
}

static inline void atomic_store_u32(volatile u32 *ptr, u32 val) {
  __atomic_store_n(ptr, val, __ATOMIC_SEQ_CST);
}

static inline u32 atomic_load_u32(const volatile u32 *ptr) {
  return __atomic_load_n(ptr, __ATOMIC_SEQ_CST);
}

static inline u32 atomic_fetch_or_u32(volatile u32 *ptr, u32 val) {
  return __atomic_fetch_or(ptr, val, __ATOMIC_SEQ_CST);
}

static inline u32 atomic_fetch_and_u32(volatile u32 *ptr, u32 val) {
  return __atomic_fetch_and(ptr, val, __ATOMIC_SEQ_CST);
}

static inline int atomic_fetch_add_i32(volatile int *ptr, int val) {
  return __atomic_fetch_add(ptr, val, __ATOMIC_SEQ_CST);
}

static inline int atomic_fetch_sub_i32(volatile int *ptr, int val) {
  return __atomic_fetch_sub(ptr, val, __ATOMIC_SEQ_CST);
}

static inline void atomic_store_i32(volatile int *ptr, int val) {
  __atomic_store_n(ptr, val, __ATOMIC_SEQ_CST);
}

static inline int atomic_load_i32(const volatile int *ptr) {
  return __atomic_load_n(ptr, __ATOMIC_SEQ_CST);
}

#endif // ATOMIC_H
