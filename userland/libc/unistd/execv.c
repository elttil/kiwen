// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

#include "exec_image.h"

int execv(const char *pathname, char *const argv[]) {
  int shm;
  size_t length;
  if (-1 == __exec_fetch(pathname, &shm, &length)) {
    return -1;
  }
  return exec_mem_from_shm(shm, length, argv);
}
