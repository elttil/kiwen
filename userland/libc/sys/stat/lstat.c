// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/stat.h>

// No filesystem here has symbolic links, so there is nothing to not follow.
int lstat(const char *path, struct stat *buf) {
  return stat(path, buf);
}
