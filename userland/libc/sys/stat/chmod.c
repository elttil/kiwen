// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

int chmod(const char *path, mode_t mode) {
  int fd = open(path, O_WRONLY);
  if (-1 == fd) {
    return -1;
  }
  if (-1 == fchmod(fd, mode)) {
    goto err_chmod;
  }
  close(fd);
  return 0;
err_chmod:
  close(fd);
  return -1;
}
