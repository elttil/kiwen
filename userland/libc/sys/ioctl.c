// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/termproto.h>

// Only TIOCGWINSZ, as a veneer over fs_control_once() with a struct term_ctl
// for programs written against a Unix terminal.
int ioctl(int fd, unsigned long request, ...) {
  if (TIOCGWINSZ != request) {
    errno = EINVAL;
    return -1;
  }

  va_list ap;
  va_start(ap, request);
  struct winsize *out = va_arg(ap, struct winsize *);
  va_end(ap);
  if (!out) {
    errno = EFAULT;
    return -1;
  }

  struct term_ctl req = {.op = TERM_CTL_SIZE};
  struct term_ctl_size size;
  size_t len = 0;
  if (ERROR_SUCCESS != fs_control_once(fd, &req, sizeof(req), &size,
                                       sizeof(size), &len) ||
      len < sizeof(size)) {
    // Not a terminal - a file, a pipe, or a server that takes no
    // control requests at all.
    errno = ENOTTY;
    return -1;
  }

  out->ws_col = (unsigned short)size.cols;
  out->ws_row = (unsigned short)size.rows;
  out->ws_xpixel = (unsigned short)size.width;
  out->ws_ypixel = (unsigned short)size.height;
  return 0;
}
