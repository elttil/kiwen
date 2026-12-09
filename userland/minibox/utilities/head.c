// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "include.h"
#include <fcntl.h>
#include <unistd.h>

#define REDUCE(var)                                                            \
  if (-1 != (var) && 0 != (var)) {                                             \
    (var)--;                                                                   \
  }                                                                            \
  if (0 == (var))                                                              \
    break;

int head(int fd, int c_limit, int n_limit) {
  for (;;) {
    char c;
    int rc = read(fd, &c, 1);
    if (-1 == rc) {
      return 0;
    }
    if (0 == rc) {
      break;
    }
    write(STDOUT_FILENO, &c, 1);
    if ('\n' == c) {
      REDUCE(n_limit);
    }
    REDUCE(c_limit);
  }
  return 1;
}

int head_main(int argc, char **argv) {
  int c_limit = -1;
  int n_limit = 10;
  for (char c; -1 != (c = getopt(argc, argv, "c:n:"));) {
    switch (c) {
    case 'c':
      n_limit = -1;
      c_limit = atoi(optarg);
      break;
    case 'n':
      n_limit = atoi(optarg);
      c_limit = -1;
      break;
    default:
      break;
    }
  }

  argc -= optind;
  argv += optind;

  if (!*argv) {
    return (head(STDIN_FILENO, c_limit, n_limit)) ? 0 : 1;
  }

  for (; *argv; argv++) {
    int fd = open(*argv, O_RDONLY);
    if (!head(fd, c_limit, n_limit)) {
      close(fd);
      return 1;
    }
    close(fd);
  }
  return 0;
}
