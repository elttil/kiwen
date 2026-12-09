// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/stat.h>
#include <unistd.h>

// Capabilities, not permission bits, decide what a process may do, so
// existence is the only thing to check.
int access(const char *path, int mode) {
  (void)mode;
  struct stat st;
  return stat(path, &st);
}
