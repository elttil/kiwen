// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "net_call.h"

int shutdown(int fd, int how) {
  struct net_ctl ctl = {.op = NET_CTL_SHUTDOWN, .arg = (u32)how};
  return -1 == __net_call(fd, &ctl, NULL, 0, NULL, 0, NULL) ? -1 : 0;
}
