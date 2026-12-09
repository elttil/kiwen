// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "include.h"
#include <stdio.h>

// Plain xterm escapes on stdout, so this also works over ssh and into a file.
int clear_main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  printf("\033[2J\033[H");
  fflush(stdout);
  return 0;
}
