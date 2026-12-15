// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <error.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/wait.h>

// Children waitod() reaped while waitpid() was looking for another one.
struct reaped {
  pid_t pid;
  int status;
};
static struct reaped *reaped;
static size_t reaped_count, reaped_capacity;

static bool claim(pid_t pid, pid_t *out_pid, int *out_status) {
  for (size_t i = 0; i < reaped_count; i++) {
    if (-1 == pid || reaped[i].pid == pid) {
      *out_pid = reaped[i].pid;
      *out_status = reaped[i].status;
      reaped[i] = reaped[--reaped_count];
      return true;
    }
  }
  return false;
}

static bool keep(pid_t pid, int status) {
  if (reaped_count == reaped_capacity) {
    size_t capacity = reaped_capacity ? 2 * reaped_capacity : 8;
    struct reaped *grown = realloc(reaped, capacity * sizeof(*reaped));
    if (!grown) {
      return false;
    }
    reaped = grown;
    reaped_capacity = capacity;
  }
  reaped[reaped_count++] = (struct reaped){pid, status};
  return true;
}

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

  pid_t got;
  int status;
  for (;;) {
    if (claim(pid, &got, &status)) {
      break;
    }
    uint8_t rc;
    err_t e = (options & WNOHANG) ? waitod_nohang(-1, &rc, &got)
                                  : waitod(-1, &rc, &got);
    if (ERROR_WAITOD_WOULD_BLOCK == e) {
      return 0;
    }
    if (ERROR_SUCCESS != e) {
      errno = error_to_errno(e);
      return -1;
    }
    status = (int)rc << 8;
    if (-1 == pid || got == pid) {
      break;
    }
    if (!keep(got, status)) {
      errno = ENOMEM;
      return -1;
    }
  }
  if (stat_loc) {
    *stat_loc = status;
  }
  return got;
}

pid_t wait(int *stat_loc) {
  return waitpid(-1, stat_loc, 0);
}
