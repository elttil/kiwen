// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef UTIME_H
#define UTIME_H
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/types.h>

struct utimbuf {
  time_t actime;
  time_t modtime;
};

int utime(const char *path, const struct utimbuf *times);
#ifdef __cplusplus
}
#endif
#endif // UTIME_H
