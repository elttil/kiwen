// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_PIPEPROTO_H
#define SYS_PIPEPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <typedefs.h>

// piped's endpoint, where a process's mount table names it. Nothing on it
// speaks fs_request.
#define PIPE_SERVICE_PATH "/ipc/pipe"

// Both pipe ends are fs_request connections: FS_OP_READ on the read end,
// FS_OP_WRITE on the write end.
//
// PIPE_OP_CREATE carries, in this order, a reply channel's writer and an
// allocator. Everything the pipe costs is charged to that allocator: its
// buffer, both connections and every request queued on them. The reply
// carries the read end then the write end on success, nothing otherwise.
enum {
  PIPE_OP_CREATE = 1,
};

struct pipe_request {
  u32 op;
};
_Static_assert(4 == sizeof(struct pipe_request), "pipe_request is ABI");

struct pipe_reply {
  err_t status;
};
_Static_assert(4 == sizeof(struct pipe_reply), "pipe_reply is ABI");

#define PIPE_BUFFER_SIZE (64 * 1024)
// Holds the one write that is waiting for room. At least FS_DATA_MAX.
#define PIPE_PARKED_WRITE_SIZE (32 * 1024)

// What sa_pipe_from() mints for one pipe. Frames: the buffer and the parked
// write, plus both connections' queues at their fullest and the kernel heap
// pages behind them.
#define PIPE_BUDGET_VIRTUAL (PIPE_BUFFER_SIZE + PIPE_PARKED_WRITE_SIZE)
#define PIPE_BUDGET_FRAMES 64

#ifdef __cplusplus
}
#endif
#endif // SYS_PIPEPROTO_H
