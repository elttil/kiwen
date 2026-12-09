// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// sync - flush cached filesystem writes to the device
// https://pubs.opengroup.org/onlinepubs/9699919799/
#include "include.h"
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int sync_main(int argc, char **argv) {
  // sync() returns void; only a per-path fsync() can report a failure.
  if (argc > 1) {
    int rc = 0;
    for (int i = 1; i < argc; i++) {
      int fd = open(argv[i], O_RDONLY);
      if (-1 == fd) {
        perror(argv[i]);
        rc = 1;
        continue;
      }
      if (-1 == fsync(fd)) {
        perror(argv[i]);
        rc = 1;
      }
      close(fd);
    }
    return rc;
  }

  sync();
  return 0;
}
