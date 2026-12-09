// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_THREAD_H
#define SYS_THREAD_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// SYS_THREAD_CREATE's first argument. The thread starts in ring 3 at
// `entry` with rdi = `arg` and rsp = `stack` exactly, and FS.BASE =
// `fsbase`. Nothing is written to its stack.
struct thread_start {
  u64 entry;
  u64 arg;
  u64 stack;
  u64 fsbase;
};
_Static_assert(sizeof(struct thread_start) == 32, "thread_start layout");

#ifdef __cplusplus
}
#endif
#endif // SYS_THREAD_H
