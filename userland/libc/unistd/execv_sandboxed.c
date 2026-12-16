// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

#include "exec_image.h"

int execv_sandboxed(const char *pathname, char *const argv[],
                    const struct sandbox *sandbox) {
  int shm;
  size_t length;
  if (-1 == __exec_fetch(pathname, &shm, &length)) {
    return -1;
  }
  return exec_mem_sandboxed_from_shm(shm, length, argv, sandbox);
}
