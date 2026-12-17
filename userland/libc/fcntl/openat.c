// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/types.h>

int __open_finish(int reply_od, int connection, int flags);

int openat(int dir, const char *file, int flags, ...) {
  mode_t mode = 0;

  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = va_arg(ap, int);
    va_end(ap);
  }

  if (AT_FDCWD == dir) {
    return open(file, flags, mode);
  }
  if ('/' == file[0]) {
    return open(file, flags, mode);
  }

  int reply_od;
  int connection;
  if (0 != open_async_on(dir, file, flags, &reply_od, &connection)) {
    return -1;
  }
  return __open_finish(reply_od, connection, flags);
}
