// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

void __cloexec_forget(int od);
void __fs_buffer_forget(int od);

err_t sa_close(int od) {
  // Before the close: after it, another thread's open can take this number
  // and mark it.
  __fs_buffer_forget(od);
  __cloexec_forget(od);
  return syscall(SYS_CLOSE, od, 0, 0, 0, 0);
}

err_t __internal_od_move(int od, bool *out_moved);

int close(int fd) {
  bool moved;
  err_t e;
  if (ERROR_SUCCESS != (e = __internal_od_move(fd, &moved))) {
    errno = error_to_errno(e);
    return -1;
  }
  RC_ERROR_TO_ERRNO(sa_close(fd));
}
