// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
/* yes.c - repeat a line forever

USE_YES(NEWTOY(yes, 0, TOYFLAG_BIN))

config YES
  bool "yes"
  default y
  help
    usage: yes [args...]

    Repeatedly output a line with all specified arguments, or 'y'.
*/

#define FOR_yes
#include "toys.h"

void yes_main(void) {
  if (0 == toys.optc) {
    for (;;) {
      puts("y");
    }
  }

  for (;; putchar('\n')) {
    for (int i = 0; i < toys.optc; i++) {
      printf("%s ", toys.optargs[i]);
    }
  }
}
