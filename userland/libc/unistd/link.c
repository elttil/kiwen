// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <unistd.h>

// No filesystem here can store a link of either kind.
int link(const char *existing, const char *new_path) {
  (void)existing;
  (void)new_path;
  errno = EPERM;
  return -1;
}

int symlink(const char *target, const char *link_path) {
  (void)target;
  (void)link_path;
  errno = EPERM;
  return -1;
}
