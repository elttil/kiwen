// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <limits.h>
#include <mount_table.h>
#include <path_resolve.h>
#include <unistd.h>

int unlink(const char *path) {
  char absolute[PATH_MAX];
  int conn_fd;
  const char *remainder;
  if (-1 == path_resolve_for_fs(path, absolute, sizeof(absolute), &conn_fd,
                                &remainder)) {
    return -1;
  }
  err_t err = fs_unlink_once(conn_fd, remainder);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return 0;
}
