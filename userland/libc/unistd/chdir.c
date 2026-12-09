// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <path_resolve.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// A server without stat cannot say what `path` is, so opening it is enough.
int chdir(const char *path) {
  char normalized[PATH_MAX];
  path_make_absolute(path, normalized, sizeof(normalized));

  int fd = open(normalized, O_RDONLY);
  if (-1 == fd) {
    return -1;
  }
  struct stat st;
  bool not_dir = ERROR_SUCCESS == fs_stat_once(fd, &st) && !S_ISDIR(st.st_mode);
  close(fd);
  if (not_dir) {
    errno = ENOTDIR;
    return -1;
  }

  setenv("PWD", normalized, 1);
  return 0;
}
