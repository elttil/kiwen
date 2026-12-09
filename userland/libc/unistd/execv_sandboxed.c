// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <unistd.h>

int execv_sandboxed(const char *pathname, char *const argv[],
                    const struct sandbox *sandbox) {
  void *buf;
  size_t len;
  int shm;
  if (-1 == read_whole_file(pathname, &buf, &len, &shm)) {
    return -1;
  }
  int rc = exec_mem_sandboxed_from_fetch(buf, len, shm, argv, sandbox);
  read_whole_file_free(buf, shm);
  return rc;
}
