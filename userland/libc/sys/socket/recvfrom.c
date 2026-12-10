// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "net_call.h"

err_t sa_recvfrom(int od, void *buf, size_t length, struct sockaddr *addr,
                  socklen_t *addrlen, u64 timeout, size_t *out_received) {
  struct net_ctl ctl = {
      .op = NET_CTL_RECVFROM,
      .arg = (u32)(length > NET_PAYLOAD_MAX ? NET_PAYLOAD_MAX : length)};
  u8 answer[sizeof(struct net_addr) + NET_PAYLOAD_MAX];
  size_t n = 0;
  int attached = -1;
  err_t e = fs_control_parked(od, &ctl, sizeof(ctl), answer, sizeof(answer),
                              &n, &attached, timeout);
  if (ERROR_SUCCESS != e) {
    return e;
  }
  sa_close(attached);
  if (n < sizeof(struct net_addr)) {
    return ERROR_GENERIC_TODO;
  }
  struct net_addr from;
  memcpy(&from, answer, sizeof(from));
  __net_addr_to(&from, addr, addrlen);
  size_t got = n - sizeof(from);
  if (got > length) {
    got = length;
  }
  memcpy(buf, answer + sizeof(from), got);
  *out_received = got;
  return ERROR_SUCCESS;
}

ssize_t recvfrom(int fd, void *buf, size_t length, int flags,
                 struct sockaddr *addr, socklen_t *addrlen) {
  if (!addr) {
    return recv(fd, buf, length, flags);
  }
  if (flags) {
    errno = EOPNOTSUPP;
    return -1;
  }
  size_t got;
  err_t e = sa_recvfrom(fd, buf, length, addr, addrlen, TIMEOUT_IPC_FOREVER,
                        &got);
  // A stream socket has one peer and no datagram to name the sender of.
  if (ERROR_ALREADY_CONNECTED == e) {
    if (addrlen) {
      *addrlen = 0;
    }
    return recv(fd, buf, length, flags);
  }
  if (ERROR_SUCCESS != e) {
    errno = __net_errno(e);
    return -1;
  }
  return (ssize_t)got;
}
