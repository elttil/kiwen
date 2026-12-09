// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

// Kept as a name, not as a mechanism: a kill is SIGKILL, and SIGKILL
// is the one signal the kernel will not let a handler see.
err_t sa_process_kill(int process) {
  return sa_signal_send(process, SIGKILL);
}

int process_kill(int process) {
  err_t err = sa_process_kill(process);
  if (ERROR_SUCCESS != err) {
    errno = error_to_errno(err);
    return -1;
  }
  return 0;
}
