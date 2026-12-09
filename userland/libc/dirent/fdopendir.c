// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <stdlib.h>

// Takes ownership of `fd`: closedir() closes it.
DIR *fdopendir(int fd) {
  DIR *rc = calloc(1, sizeof(DIR));
  if (!rc) {
    return NULL;
  }
  rc->fd = fd;
  return rc;
}
