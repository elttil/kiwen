// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <limits.h>
#include <path_resolve.h>
#include <stdio.h>

int rename(const char *old, const char *new) {
  char old_absolute[PATH_MAX], new_absolute[PATH_MAX];
  int old_fd, new_fd;
  const char *old_rest, *new_rest;
  if (-1 == path_resolve_for_fs(old, old_absolute, sizeof(old_absolute),
                                &old_fd, &old_rest) ||
      -1 == path_resolve_for_fs(new, new_absolute, sizeof(new_absolute),
                                &new_fd, &new_rest)) {
    return -1;
  }
  if (old_fd != new_fd) {
    errno = EXDEV;
    return -1;
  }
  err_t err = fs_rename_once(old_fd, old_rest, new_rest);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return 0;
}
