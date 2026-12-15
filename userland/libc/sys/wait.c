// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <error.h>
#include <stdint.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <syscalls.h>
#include <unistd.h>

pid_t waitpid(pid_t pid, int *stat_loc, int options) {
  if (options & ~(WNOHANG | WUNTRACED | WCONTINUED)) {
    errno = EINVAL;
    return -1;
  }
  // No process groups exist, so every child is in the caller's.
  if (0 == pid) {
    pid = -1;
  } else if (pid < -1) {
    errno = ECHILD;
    return -1;
  }

  // -1 waits for any child, else a handle to the one asked for.
  int child = -1;
  if (-1 != pid) {
    err_t e = sa_process_from_pid(OD_SELF, pid, &child);
    // Not this process or a descendant of it, or already reaped.
    if (ERROR_TASK_NOT_FOUND == e) {
      errno = ECHILD;
      return -1;
    }
    if (ERROR_SUCCESS != e) {
      errno = error_to_errno(e);
      return -1;
    }
  }

  pid_t got;
  uint8_t rc;
  err_t e = (options & WNOHANG) ? waitod_nohang(child, &rc, &got)
                                : waitod(child, &rc, &got);
  close(child);
  if (ERROR_WAITOD_WOULD_BLOCK == e) {
    return 0;
  }
  // Another thread reaped it after the handle was taken.
  if (ERROR_NOT_A_PROCESS == e) {
    errno = ECHILD;
    return -1;
  }
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  if (stat_loc) {
    *stat_loc = (int)rc << 8;
  }
  return got;
}

pid_t wait(int *stat_loc) {
  return waitpid(-1, stat_loc, 0);
}
