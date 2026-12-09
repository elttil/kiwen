// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <syscalls.h>

int pthread_kill(pthread_t thread, int sig) {
  if (sig < 0 || sig >= NSIG) {
    return EINVAL;
  }
  int od = (thread == pthread_self()) ? OD_SELF : thread->od;
  if (-1 == od) {
    return ESRCH;
  }
  if (0 == sig) {
    return 0;
  }
  err_t e;
  if (ERROR_SUCCESS != (e = sa_signal_send(od, sig))) {
    return error_to_errno(e);
  }
  return 0;
}
