// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/fopen.html
FILE *fopen(const char *pathname, const char *mode) {
  int flag = 0;
  for (const char *m = mode; *m; m++) {
    // r or rb
    // Open file for reading.
    // w or wb
    // Truncate to zero length or create file for writing.
    // a or ab
    // Append; open or create file for writing at
    // end-of-file.
    switch (*m) {
    case 'r':
      flag |= O_READ;
      break;
    case 'w':
      flag |= O_WRITE | O_CREAT | O_TRUNC;
      break;
    case 'a':
      flag |= O_WRITE | O_CREAT | O_APPEND;
      break;
    case '+':
      flag |= O_READ | O_WRITE;
      break;
    }
  }

  int fd = open(pathname, flag, 0);
  if (-1 == fd) {
    return NULL;
  }

  FILE *r = fdopen(fd, mode);
  if (!r) {
    close(fd);
    return NULL;
  }
  r->has_control_over_the_fd = 1;
  return r;
}
