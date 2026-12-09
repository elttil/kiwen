// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_IPC_CONTROL_H
#define SYS_IPC_CONTROL_H
#ifdef __cplusplus
extern "C" {
#endif

// Writes the od's blocking-mode flags (0, or O_NONBLOCK) to the int that
// the argument points to.
#define IPC_CONTROL_GETFL 0
// Sets O_NONBLOCK on the od - no other flag is settable this way. Only the
// kernel object sees it; fcntl() also tells the od's server.
#define IPC_CONTROL_SETFL 1
// 2 is retired.
// The argument is a `const struct timespec *`, NULL for forever: how long an
// ipc_send/ipc_recv/read on a channel end waits before ERROR_TIMEOUT. It is
// the field O_NONBLOCK is stored in: zero sets O_NONBLOCK, anything else
// clears it.
#define IPC_CONTROL_SET_TIMEOUT 3

#ifndef KERNEL
int ipc_control(int od, int cmd, ...);
#endif

#ifdef __cplusplus
}
#endif
#endif // SYS_IPC_CONTROL_H
