// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdio.h>
#include <string.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/perror.html
void perror(const char *s) {
  const char *message = strerror(errno);
  if (s && '\0' != *s) {
    fprintf(stderr, "%s: %s\n", s, message);
  } else {
    fprintf(stderr, "%s\n", message);
  }
}
