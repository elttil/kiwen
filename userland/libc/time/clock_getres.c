// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <time.h>

// TODO: FIXME: STUB
int clock_getres(clockid_t clock_id, struct timespec *res) {
  (void)clock_id;
  if (res) {
    *res = (struct timespec){.tv_nsec = 1};
  }
  return 0;
}
