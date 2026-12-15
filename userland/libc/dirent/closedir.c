// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <stdlib.h>
#include <unistd.h>

int closedir(DIR *dir) {
  sa_close(dir->od);
  free(dir->batch);
  free(dir->mounts);
  free(dir);
  return 0;
}
