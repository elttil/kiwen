// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <error.h>
#include <unistd.h>

err_t sa_sendfd(int od, int inc_od) {
  (void)od;
  (void)inc_od;
  sa_assert_todo(0 && "sa_sendfd() not implemented");
  return ERROR_OPERATION_NOT_SUPPORTED;
}

int sendfd(int fd, int inc_fd) {
  err_t error = sa_sendfd(fd, inc_fd);
  if (ERROR_SUCCESS != error) {
    errno = error_to_errno(error);
    return -1;
  }
  return 0;
}
