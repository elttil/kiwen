// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <libgen.h>
#include <string.h>

char *basename(char *path) {
  if (!path || !*path) {
    return ".";
  }
  size_t i = strlen(path) - 1;
  for (; i > 0 && '/' == path[i]; i--) {
    path[i] = '\0';
  }
  for (; i > 0 && '/' != path[i - 1]; i--) {
  }
  return path + i;
}
