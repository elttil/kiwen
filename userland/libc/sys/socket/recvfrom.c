// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <string.h>

#include "net_call.h"

ssize_t recvfrom(int fd, void *buf, size_t length, int flags,
                 struct sockaddr *addr, socklen_t *addrlen) {
  if (!addr) {
    return recv(fd, buf, length, flags);
  }
  if (flags) {
    errno = EOPNOTSUPP;
    return -1;
  }
  struct net_ctl ctl = {
      .op = NET_CTL_RECVFROM,
      .arg = (u32)(length > NET_PAYLOAD_MAX ? NET_PAYLOAD_MAX : length)};
  u8 answer[sizeof(struct net_addr) + NET_PAYLOAD_MAX];
  int n = __net_call(fd, &ctl, NULL, 0, answer, sizeof(answer), NULL);
  if (-1 == n) {
    // A stream socket has one peer and no datagram to name the sender of.
    if (EISCONN == errno) {
      if (addrlen) {
        *addrlen = 0;
      }
      return recv(fd, buf, length, flags);
    }
    return -1;
  }
  if ((size_t)n < sizeof(struct net_addr)) {
    errno = EIO;
    return -1;
  }
  struct net_addr from;
  memcpy(&from, answer, sizeof(from));
  __net_addr_to(&from, addr, addrlen);
  size_t got = (size_t)n - sizeof(from);
  if (got > length) {
    got = length;
  }
  memcpy(buf, answer + sizeof(from), got);
  return (ssize_t)got;
}
