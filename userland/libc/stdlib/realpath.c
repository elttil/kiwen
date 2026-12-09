// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <path_resolve.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// With no symbolic links, the canonical path is the normalized absolute one.
char *realpath(const char *path, char *resolved) {
  if (!path) {
    errno = EINVAL;
    return NULL;
  }
  char buf[PATH_MAX];
  if (0 == path_make_absolute(path, buf, sizeof(buf))) {
    errno = ENAMETOOLONG;
    return NULL;
  }
  struct stat st;
  if (0 != stat(buf, &st)) {
    return NULL;
  }
  if (!resolved) {
    return strdup(buf);
  }
  memcpy(resolved, buf, strlen(buf) + 1);
  return resolved;
}
