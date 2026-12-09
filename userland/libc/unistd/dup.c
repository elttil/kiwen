// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

err_t sa_dup(int od, int offset, int *out_od) {
  return syscall(SYS_DUP, od, offset, (u64)out_od, (u64)sa_default_allocator(),
                 0);
}

int dup(int fd) {
  int out;
  err_t err;
  if (ERROR_SUCCESS != (err = sa_dup(fd, 0, &out))) {
    errno = error_to_errno(err);
    return -1;
  }
  return out;
}
