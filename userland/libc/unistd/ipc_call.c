// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

int ipc_call(int od, const void *buf, size_t length, const int *ods,
             size_t od_count, u64 timeout) {
  int reply;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_ipc_call(od, buf, length, ods, od_count, &reply, timeout))) {
    errno = error_to_errno(e);
    return -1;
  }
  return reply;
}
