// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef TYPES_H
#define TYPES_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <typedefs.h>
typedef i64 time_t;
typedef int pid_t;
typedef u16 dev_t;
typedef u32 uid_t;
typedef u32 ino_t;
typedef unsigned int mode_t;
typedef u16 nlink_t;
typedef u32 gid_t;
typedef i64 off_t;
typedef i64 blksize_t;
typedef i64 blkcnt_t;
typedef i64 suseconds_t;
typedef i64 ssize_t;
#ifdef __cplusplus
}
#endif
#endif // TYPES_H
