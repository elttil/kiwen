// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <sys/ipc_control.h>
#include <unistd.h>

#include "net_call.h"

err_t __cloexec_set(int od, bool on);

int accept4(int fd, struct sockaddr *addr, socklen_t *addrlen, int flags) {
  if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
    errno = EINVAL;
    return -1;
  }
  struct net_ctl ctl = {.op = NET_CTL_ACCEPT,
                        .arg =
                            (flags & SOCK_NONBLOCK) ? NET_ACCEPT_NONBLOCK : 0};
  struct net_addr peer = {0};
  int accepted = -1;
  if (-1 == __net_call(fd, &ctl, NULL, 0, &peer, sizeof(peer), &accepted)) {
    return -1;
  }
  if (-1 == accepted) {
    errno = EIO;
    return -1;
  }
  // netd has the flag from the request; this is the od's own copy of it.
  if (flags & SOCK_NONBLOCK) {
    ipc_control(accepted, IPC_CONTROL_SETFL, O_NONBLOCK);
  }
  err_t e;
  if ((flags & SOCK_CLOEXEC) &&
      ERROR_SUCCESS != (e = __cloexec_set(accepted, true))) {
    close(accepted);
    errno = error_to_errno(e);
    return -1;
  }
  __net_addr_to(&peer, addr, addrlen);
  return accepted;
}

int accept(int fd, struct sockaddr *addr, socklen_t *addrlen) {
  return accept4(fd, addr, addrlen, 0);
}
