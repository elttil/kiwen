// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_IPC_CONTROL_H
#define SYS_IPC_CONTROL_H
#ifdef __cplusplus
extern "C" {
#endif

// Per-fd IPC behavior control - blocking mode and IPC timeout. These
// are properties of a channel-backed fd, not filesystem metadata, so they live
// under their own syscall (SYS_IPC_CONTROL) instead of a POSIX-fcntl-
// shaped one - see include/syscalls.h's SYS_FCNTL retirement comment
// and kernel/task.c's task_ipc_control().

// Writes the fd's blocking-mode flags (0, or O_NONBLOCK) to the int that
// the argument points to.
#define IPC_CONTROL_GETFL 0
// Sets O_NONBLOCK on the fd - no other flag is settable this way. Only the
// kernel object sees it; fcntl() also tells the fd's server.
#define IPC_CONTROL_SETFL 1
// 2 retired: was IPC_CONTROL_SET_TIMEOUT_MS, an int of ms.
// The argument is a `const struct timespec *`, NULL for forever: how long a
// *blocking* ipc_send/ipc_recv/read on this fd waits before giving up with
// ERROR_TIMEOUT instead of waiting forever, rounded up to whole ms. Ignored
// on an fd that is not a channel end, and on a non-blocking (O_NONBLOCK'd)
// fd.
#define IPC_CONTROL_SET_TIMEOUT 3

#ifndef KERNEL
int ipc_control(int fd, int cmd, ...);
#endif

#ifdef __cplusplus
}
#endif
#endif // SYS_IPC_CONTROL_H
