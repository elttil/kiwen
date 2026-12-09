// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>

#include "net_call.h"

ssize_t sendto(int fd, const void *buf, size_t length, int flags,
               const struct sockaddr *addr, socklen_t addrlen) {
  if (!addr) {
    return send(fd, buf, length, flags);
  }
  if (flags & ~MSG_NOSIGNAL) {
    errno = EOPNOTSUPP;
    return -1;
  }
  struct net_ctl ctl = {.op = NET_CTL_SENDTO};
  if (!__net_addr_from(addr, addrlen, &ctl.addr)) {
    return -1;
  }
  if (-1 == __net_call(fd, &ctl, buf, length, NULL, 0, NULL)) {
    return -1;
  }
  return (ssize_t)length;
}
