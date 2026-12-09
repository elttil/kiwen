// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <error.h>
#include <unistd.h>

err_t sa_recvfd(int od, int *out_od) {
  (void)od;
  (void)out_od;
  sa_assert_todo(0 && "sa_recvfd() not implemented");
  return ERROR_OPERATION_NOT_SUPPORTED;
}

int recvfd(int fd) {
  int out;
  err_t error = sa_recvfd(fd, &out);
  if (ERROR_SUCCESS != error) {
    errno = error_to_errno(error);
    return -1;
  }
  return out;
}
