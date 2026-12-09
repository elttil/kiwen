// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

int exec_mem_from_fetch(void *addr, size_t size, int shm, char *const argv[]) {
  if (-1 != shm) {
    return exec_mem_from_shm(shm, size, argv);
  }
  return exec_mem(addr, size, argv);
}

int exec_mem_sandboxed_from_fetch(void *addr, size_t size, int shm,
                                  char *const argv[],
                                  const struct sandbox *sandbox) {
  if (-1 != shm) {
    return exec_mem_sandboxed_from_shm(shm, size, argv, sandbox);
  }
  return exec_mem_sandboxed(addr, size, argv, sandbox);
}
