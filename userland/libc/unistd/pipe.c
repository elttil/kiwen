// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <fcntl.h>
#include <mount_table.h>
#include <sys/mman.h>
#include <sys/pipeproto.h>
#include <unistd.h>

static err_t endpoint_find(int *out_endpoint) {
  const char *remainder;
  if (-1 == mount_table_resolve(PIPE_SERVICE_PATH, out_endpoint, &remainder) ||
      '\0' != *remainder) {
    return ERROR_NO_FILE;
  }
  return ERROR_SUCCESS;
}

static err_t pipe_request(int endpoint, int allocator, int fd[2]) {
  int budget;
  TRY(sa_alloc_mint(allocator, ALLOC_TIER_BEST_EFFORT, PIPE_BUDGET_VIRTUAL,
                    PIPE_BUDGET_FRAMES, &budget));
  struct pipe_request req = {.op = PIPE_OP_CREATE};
  int reply_reader;
  err_t e = sa_ipc_call_from(allocator, endpoint, &req, sizeof(req), &budget, 1,
                             &reply_reader, TIMEOUT_IPC_DEFAULT);
  close(budget);
  TRY(e);

  struct pipe_reply reply;
  u64 length = 0;
  u64 count = 0;
  int ends[2] = {-1, -1};
  e = sa_ipc_recv(reply_reader, &reply, sizeof(reply), &length, ends, 2,
                  &count, TIMEOUT_IPC_DEFAULT);
  close(reply_reader);
  if (ERROR_SUCCESS == e && length < sizeof(reply)) {
    e = ERROR_GENERIC_TODO;
  }
  if (ERROR_SUCCESS == e) {
    e = reply.status;
  }
  if (ERROR_SUCCESS == e && 2 != count) {
    e = ERROR_GENERIC_TODO;
  }
  if (ERROR_SUCCESS != e) {
    for (u64 i = 0; i < count && i < 2; i++) {
      close(ends[i]);
    }
    return e;
  }
  fd[0] = ends[0];
  fd[1] = ends[1];
  return ERROR_SUCCESS;
}

err_t sa_pipe_from(int allocator, int fd[2]) {
  int endpoint;
  TRY(endpoint_find(&endpoint));
  return pipe_request(endpoint, allocator, fd);
}

int pipe(int fd[2]) {
  err_t e;
  if (ERROR_SUCCESS != (e = sa_pipe_from(sa_default_allocator(), fd))) {
    errno = error_to_errno(e);
    return -1;
  }
  return 0;
}
