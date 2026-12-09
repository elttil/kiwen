// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <stdlib.h>

// Takes ownership of `od`: closedir() closes it.
DIR *fdopendir(int od) {
  DIR *rc = calloc(1, sizeof(DIR));
  if (!rc) {
    return NULL;
  }
  rc->od = od;
  return rc;
}
