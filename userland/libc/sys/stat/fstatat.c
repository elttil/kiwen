// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

int fstatat(int dir, const char *path, struct stat *buf, int flags) {
  if (flags & ~AT_SYMLINK_NOFOLLOW) {
    errno = EINVAL;
    return -1;
  }
  int fd = openat(dir, path, O_RDONLY);
  if (-1 == fd) {
    return -1;
  }
  int rc = fstat(fd, buf);
  close(fd);
  return rc;
}
