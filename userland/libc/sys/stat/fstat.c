// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <error.h>
#include <stdio.h>
#include <sys/stat.h>

int fstat(int fd, struct stat *buf) {
  err_t err = fs_stat_once(fd, buf);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return 0;
}
