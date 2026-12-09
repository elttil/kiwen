// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_TSC_H
#define SYS_TSC_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <typedefs.h>

// Ring 3 may rdtsc: the kernel never sets CR4.TSD.
static inline u64 rdtsc_cycles(void) {
  u32 lo, hi;
  __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
  return ((u64)hi << 32) | lo;
}

// The kernel's boot-time TSC calibration. A syscall; prefer tsc_mhz_cached().
err_t sa_tsc_mhz(u64 *out_mhz);

// Lazily queries and caches sa_tsc_mhz() for the life of the process.
u64 tsc_mhz_cached(void);

#ifdef __cplusplus
}
#endif
#endif // SYS_TSC_H
