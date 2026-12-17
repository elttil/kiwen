// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <sys/stat.h>

int fchmod(int fd, mode_t mode) {
  err_t err = fs_chmod_once(fd, (int)mode);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return 0;
}
