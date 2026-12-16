// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

void __cloexec_forget(int od);
void __fs_buffer_forget(int od);

err_t sa_dup2(int old_od, int new_od) {
  // Before new_od is replaced: detaching its buffer needs the connection it
  // still is.
  if (old_od != new_od) {
    __fs_buffer_forget(new_od);
  }
  err_t e =
      syscall(SYS_DUP2, old_od, new_od, (u64)sa_default_allocator(), 0, 0);
  if (ERROR_SUCCESS == e && old_od != new_od) {
    __cloexec_forget(new_od);
  }
  return e;
}

err_t __internal_od_move(int od, bool *out_moved);

int dup2(int oldfd, int newfd) {
  bool moved = false;
  err_t err;
  if (oldfd != newfd &&
      ERROR_SUCCESS != (err = __internal_od_move(newfd, &moved))) {
    errno = error_to_errno(err);
    return -1;
  }
  if (ERROR_SUCCESS == (err = sa_dup2(oldfd, newfd))) {
    return newfd;
  }
  // The program never held newfd, so it must not find it open after a failure.
  if (moved) {
    UNUSED(sa_close(newfd));
  }
  RC_ERROR_TO_ERRNO(err);
}
