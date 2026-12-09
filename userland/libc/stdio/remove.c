// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int remove(const char *path) {
  struct stat st;
  if (-1 == stat(path, &st)) {
    return -1;
  }
  return S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path);
}
