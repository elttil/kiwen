// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <signal.h>

static int valid(int sig) {
  if (sig <= 0 || sig >= NSIG) {
    errno = EINVAL;
    return 0;
  }
  return 1;
}

int sigemptyset(sigset_t *set) {
  *set = 0;
  return 0;
}

int sigfillset(sigset_t *set) {
  *set = ~0UL >> (8 * sizeof(sigset_t) - NSIG) & ~1UL;
  return 0;
}

int sigaddset(sigset_t *set, int sig) {
  if (!valid(sig)) {
    return -1;
  }
  *set |= 1UL << sig;
  return 0;
}

int sigdelset(sigset_t *set, int sig) {
  if (!valid(sig)) {
    return -1;
  }
  *set &= ~(1UL << sig);
  return 0;
}

int sigismember(const sigset_t *set, int sig) {
  if (!valid(sig)) {
    return -1;
  }
  return (*set >> sig) & 1;
}
