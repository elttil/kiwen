// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <string.h>

#include "net_call.h"

int getsockopt(int fd, int level, int name, void *value, socklen_t *length) {
  if (!value || !length) {
    errno = EINVAL;
    return -1;
  }
  struct net_ctl ctl = {
      .op = NET_CTL_GETSOCKOPT, .level = (u32)level, .name = (u32)name};
  i32 answer = 0;
  if (-1 == __net_call(fd, &ctl, NULL, 0, &answer, sizeof(answer), NULL)) {
    return -1;
  }
  if (SOL_SOCKET == level && SO_ERROR == name) {
    answer = error_to_errno((err_t)answer);
  }
  size_t n = *length < sizeof(answer) ? *length : sizeof(answer);
  memcpy(value, &answer, n);
  *length = (socklen_t)n;
  return 0;
}
