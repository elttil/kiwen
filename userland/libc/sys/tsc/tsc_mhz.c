// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/tsc.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_tsc_mhz(u64 *out_mhz) {
  return syscall(SYS_TSC_MHZ, (u64)out_mhz, 0, 0, 0, 0);
}

u64 tsc_mhz_cached(void) {
  static u64 mhz = 0;
  if (0 == mhz) {
    sa_tsc_mhz(&mhz);
  }
  return mhz;
}
