// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <unistd.h>
#include <stdlib.h>

int closedir(DIR *dir) {
  if (-1 != dir->fd) {
    close(dir->fd);
  }
  free(dir->batch);
  free(dir->mounts);
  free(dir);
  return 0;
}
