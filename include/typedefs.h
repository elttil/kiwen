// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef TYPEDEFS_H
#define TYPEDEFS_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stdint.h>

// Kernel only: this header reaches every program through sys/types.h.
#ifdef KERNEL
#define unlikely(expr) __builtin_expect(!!(expr), 0)
#define likely(expr) __builtin_expect(!!(expr), 1)
#endif

#define PTR_ASSIGN(ptr, value)                                                 \
  if ((ptr)) {                                                                 \
    *(ptr) = (value);                                                          \
  }

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uintptr_t uptr;
typedef uintptr_t vaddr_t;
typedef u64 paddr_t;

typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

#define U32_MAX 4294967295
#ifdef __cplusplus
}
#endif
#endif
