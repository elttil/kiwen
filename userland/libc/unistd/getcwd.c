// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

char *getcwd(char *buf, size_t size) {
  const char *cwd = getenv("PWD");
  if (!cwd) {
    cwd = "/";
  }

  size_t len = strlen(cwd);
  if (len + 1 > size) {
    errno = ERANGE;
    return NULL;
  }

  memcpy(buf, cwd, len + 1);
  return buf;
}
