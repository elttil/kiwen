// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "net_call.h"

int listen(int fd, int backlog) {
  struct net_ctl ctl = {.op = NET_CTL_LISTEN,
                        .arg = backlog < 0 ? 0 : (u32)backlog};
  return -1 == __net_call(fd, &ctl, NULL, 0, NULL, 0, NULL) ? -1 : 0;
}
