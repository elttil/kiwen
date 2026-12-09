// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../sys/usage/usage_client.h"
#include <unistd.h>

// 1 when usaged cannot say, as for a process whose parent has gone.
pid_t getppid(void) {
  struct usage_process p;
  bool found;
  if (!usage_client_process(getpid(), &p, &found) || !found ||
      0 == p.parent_pid) {
    return 1;
  }
  return (pid_t)p.parent_pid;
}
