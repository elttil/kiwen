// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_TIMES_H
#define SYS_TIMES_H
#ifdef __cplusplus
extern "C" {
#endif
#include <time.h>

struct tms {
  clock_t tms_utime;
  clock_t tms_stime;
  clock_t tms_cutime;
  clock_t tms_cstime;
};

// The kernel keeps no per-process CPU time: every tms field is 0.
clock_t times(struct tms *buf);

#ifdef __cplusplus
}
#endif
#endif // SYS_TIMES_H
