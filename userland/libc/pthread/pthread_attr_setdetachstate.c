// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>

int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate) {
  if (PTHREAD_CREATE_JOINABLE != detachstate &&
      PTHREAD_CREATE_DETACHED != detachstate) {
    return EINVAL;
  }
  attr->detach_state = detachstate;
  return 0;
}
