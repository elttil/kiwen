// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/ipc_control.h>
#include <syscall.h>
#include <syscalls.h>
#include <tb/sv.h>
#include <unistd.h>

// What open() and openat() return, once the open has been sent.
int __open_finish(int reply_od, int connection, int flags) {
  int fd = open_result(reply_od, connection);
  if (-1 == fd) {
    return -1;
  }
  // The server already has the flag, from the open itself.
  if ((flags & O_NONBLOCK) &&
      -1 == ipc_control(fd, IPC_CONTROL_SETFL, O_NONBLOCK)) {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }

  // According to POSIX, open() has to return the first available fd.
  // Since we use IPC and create a channel reader/writer, the fd received
  // in the channel will not be the first available fd at the time
  // open() was called. I would complain about the programs that rely
  // on this behavior rather than doing something sane like dup/dup2
  // *cough* *cough* curl *cough* *cough*. But in the end, it is what
  // POSIX says that matters. ¯\_(ツ)_/¯
  int tmp = dup(fd);
  close(fd);
  fd = tmp;

  return fd;
}

int open(const char *file, int flags, ...) {
  mode_t mode = 0;
  (void)mode;

  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = va_arg(ap, int);
    va_end(ap);
  }

  int reply_od;
  int connection;
  if (0 != open_async(file, flags, &reply_od, &connection)) {
    return -1;
  }
  return __open_finish(reply_od, connection, flags);
}
