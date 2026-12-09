// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

static const char *names[] = {
    "NUL", "SOH", "STX", "ETX", "EOT", "ENQ", "ACK", "BEL", "BS",  "HT",  "LF",
    "VT",  "FF",  "CR",  "SO",  "SI",  "DLE", "DC1", "DC2", "DC3", "DC4", "NAK",
    "SYN", "ETB", "CAN", "EM",  "SUB", "ESC", "FS",  "GS",  "RS",  "US",
};

#ifndef MINIBOX
#define ascii_main main
#endif

int ascii_main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  for (int i = 0; i < 8; i++) {
    printf("Dec Hex %s ", (i < 2) ? "   " : " ");
  }
  printf("\n");
  for (int i = 0; i < 0x10; i++) {
    int val = i;
    printf("%3d  %02X %-3s ", val, val, names[val]);
    val += 0x10;
    printf("%3d  %02X %-3s ", val, val, names[val]);
    for (int j = 0; j < 6; j++) {
      val += 0x10;
      if (0x7F == val) {
        printf("%3d  %02X DEL ", val, val);
      } else {
        printf("%3d  %02X %-1c ", val, val, val);
      }
    }
    printf("\n");
  }
  return 0;
}
