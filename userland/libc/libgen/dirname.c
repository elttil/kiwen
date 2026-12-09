// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <libgen.h>
#include <string.h>

char *dirname(char *path) {
  if (!path || !*path) {
    return ".";
  }
  size_t i = strlen(path) - 1;
  for (; '/' == path[i]; i--) {
    if (0 == i) {
      return "/";
    }
  }
  for (; '/' != path[i]; i--) {
    if (0 == i) {
      return ".";
    }
  }
  for (; '/' == path[i]; i--) {
    if (0 == i) {
      return "/";
    }
  }
  path[i + 1] = '\0';
  return path;
}
