// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <stdbool.h>
#include <limits.h>
#include <mount_table.h>
#include <path_resolve.h>
#include <string.h>
#include <unistd.h>

// Checked on the caller's spelling: resolution drops "." and folds "..".
static bool last_component_is_dot(const char *path) {
  size_t end = strlen(path);
  while (end > 0 && '/' == path[end - 1]) {
    end--;
  }
  size_t start = end;
  while (start > 0 && '/' != path[start - 1]) {
    start--;
  }
  size_t len = end - start;
  return (1 == len && '.' == path[start]) ||
         (2 == len && '.' == path[start] && '.' == path[start + 1]);
}

int rmdir(const char *path) {
  if (last_component_is_dot(path)) {
    errno = EINVAL;
    return -1;
  }
  char absolute[PATH_MAX];
  int conn_fd;
  const char *remainder;
  if (-1 == path_resolve_for_fs(path, absolute, sizeof(absolute), &conn_fd,
                                &remainder)) {
    return -1;
  }
  err_t err = fs_rmdir_once(conn_fd, remainder);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return 0;
}
