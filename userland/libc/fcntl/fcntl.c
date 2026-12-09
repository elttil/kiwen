// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/ipc_control.h>
#include <unistd.h>

bool __cloexec_get(int od);
err_t __cloexec_set(int od, bool on);

int fcntl(int fd, int cmd, ...) {
  if (F_DUPFD == cmd) {
    va_list ap;
    va_start(ap, cmd);
    int lowest = va_arg(ap, int);
    va_end(ap);
    int out;
    err_t e;
    if (ERROR_SUCCESS != (e = sa_dup(fd, lowest, &out))) {
      errno = error_to_errno(e);
      return -1;
    }
    return out;
  }
  if (F_GETFL == cmd) {
    return ipc_control(fd, IPC_CONTROL_GETFL, 0);
  }
  if (F_GETFD == cmd) {
    if (-1 == ipc_control(fd, IPC_CONTROL_GETFL, 0)) {
      return -1;
    }
    return __cloexec_get(fd) ? FD_CLOEXEC : 0;
  }
  if (F_SETFD == cmd) {
    va_list ap;
    va_start(ap, cmd);
    int flags = va_arg(ap, int);
    va_end(ap);
    if (-1 == ipc_control(fd, IPC_CONTROL_GETFL, 0)) {
      return -1;
    }
    err_t e;
    if (ERROR_SUCCESS != (e = __cloexec_set(fd, flags & FD_CLOEXEC))) {
      errno = error_to_errno(e);
      return -1;
    }
    return 0;
  }
  // TODO: FIXME: STUB
  if (F_GETLK == cmd || F_SETLK == cmd || F_SETLKW == cmd) {
    errno = ENOLCK;
    return -1;
  }
  if (F_SETFL != cmd) {
    errno = EINVAL;
    return -1;
  }
  va_list ap;
  va_start(ap, cmd);
  int flags = va_arg(ap, int) & O_NONBLOCK;
  va_end(ap);

  // A reader has no server to tell; one not on libfsserver keeps no flag.
  err_t e = fs_setfl_once(fd, flags);
  if (ERROR_SUCCESS != e && ERROR_OD_HAS_NO_IPC_SEND != e &&
      ERROR_OPERATION_NOT_SUPPORTED != e) {
    errno = error_to_errno(e);
    return -1;
  }
  return ipc_control(fd, IPC_CONTROL_SETFL, flags);
}
