// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>

#include "net_call.h"

int setsockopt(int fd, int level, int name, const void *value,
               socklen_t length) {
  if (!value && length) {
    errno = EINVAL;
    return -1;
  }
  struct net_ctl ctl = {
      .op = NET_CTL_SETSOCKOPT, .level = (u32)level, .name = (u32)name};
  return -1 == __net_call(fd, &ctl, value, length, NULL, 0, NULL) ? -1 : 0;
}
