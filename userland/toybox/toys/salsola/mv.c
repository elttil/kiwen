// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
/* mv.c - rename OLD to NEW, replacing NEW if it exists

USE_MV(NEWTOY(mv, "<2>2", TOYFLAG_BIN))

config MV
  bool "mv"
  default y
  help
    usage: mv OLD NEW

    Rename OLD to NEW, replacing NEW if it exists.
*/

#define FOR_mv
#include "toys.h"

void mv_main(void) {
  if (-1 == rename(toys.optargs[0], toys.optargs[1])) {
    perror_exit("rename");
  }
}
