// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "net_call.h"

int connect(int fd, const struct sockaddr *addr, socklen_t addrlen) {
  struct net_ctl ctl = {.op = NET_CTL_CONNECT};
  if (!__net_addr_from(addr, addrlen, &ctl.addr)) {
    return -1;
  }
  return -1 == __net_call(fd, &ctl, NULL, 0, NULL, 0, NULL) ? -1 : 0;
}
