// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// mv OLD NEW - rename OLD to NEW, replacing NEW if it exists
#include "include.h"
#include <stdio.h>

int mv_main(int argc, char **argv) {
  if (3 != argc) {
    fprintf(stderr, "usage: mv OLD NEW\n");
    return 1;
  }
  if (-1 == rename(argv[1], argv[2])) {
    perror("rename");
    return 1;
  }
  return 0;
}
