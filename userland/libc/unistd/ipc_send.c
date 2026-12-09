// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <syscalls.h>
#include <unistd.h>

ssize_t ipc_send(int od, const void *buf, size_t length, const int *ods,
                 size_t od_count, u64 timeout) {
  if (od_count > IPC_MAX_ODS) {
    errno = error_to_errno(ERROR_IPC_MESSAGE_TOO_LARGE);
    return -1;
  }
  u64 out;
  err_t error = sa_ipc_send(od, buf, length, ods, od_count, &out, timeout);
  if (ERROR_SUCCESS != error) {
    errno = error_to_errno(error);
    return -1;
  }
  return out;
}
