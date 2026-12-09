// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

// Any other pgid reaches only the process with that pid.
int killpg(pid_t pgrp, int sig) {
  if (pgrp <= 1) {
    errno = EINVAL;
    return -1;
  }
  return kill(getpgrp() == pgrp ? 0 : pgrp, sig);
}
