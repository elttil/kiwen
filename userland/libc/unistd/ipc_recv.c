// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <syscalls.h>
#include <unistd.h>

ssize_t ipc_recv(int od, void *buf, size_t length, int *ods, size_t od_capacity,
                 size_t *out_od_count, u64 timeout) {
  if (od_capacity > IPC_MAX_ODS) {
    od_capacity = IPC_MAX_ODS;
  }
  u64 out_len, count = 0;
  err_t error =
      sa_ipc_recv(od, buf, length, &out_len, ods, od_capacity, &count, timeout);
  if (out_od_count) {
    *out_od_count = (ERROR_SUCCESS == error) ? count : 0;
  }
  // Empty and the peer gone: POSIX read() reports that EOF as 0, not -1.
  if (ERROR_IPC_CHANNEL_CLOSED == error) {
    return 0;
  }
  if (ERROR_SUCCESS != error) {
    errno = error_to_errno(error);
    return -1;
  }
  return out_len;
}
