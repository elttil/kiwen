// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "net_call.h"

int getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen) {
  struct net_ctl ctl = {.op = NET_CTL_GETPEERNAME};
  struct net_addr answer = {0};
  if (-1 == __net_call(fd, &ctl, NULL, 0, &answer, sizeof(answer), NULL)) {
    return -1;
  }
  __net_addr_to(&answer, addr, addrlen);
  return 0;
}
