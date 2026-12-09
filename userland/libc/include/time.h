// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LIBC_TIME_H
#define LIBC_TIME_H
#include <sys/time.h>
#ifdef __cplusplus
extern "C" {
#endif

int nanosleep(const struct timespec *req, struct timespec *rem);

#ifdef __cplusplus
}
#endif
#endif // LIBC_TIME_H
