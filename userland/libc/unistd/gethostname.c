// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// $HOSTNAME if set, else the system's name.
int gethostname(char *name, size_t len) {
  const char *host = getenv("HOSTNAME");
  if (!host || !*host) {
    host = "salsola";
  }
  size_t n = strlen(host);
  if (n + 1 > len) {
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(name, host, n + 1);
  return 0;
}
