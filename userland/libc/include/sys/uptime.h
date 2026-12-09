// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_UPTIME_H
#define SYS_UPTIME_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <time.h>
#include <typedefs.h>

// Time since boot.
err_t sa_uptime(struct timespec *out);
err_t sa_uptime_ms(u64 *out_ms);
u64 uptime_ms(void);

#ifdef __cplusplus
}
#endif
#endif // SYS_UPTIME_H
