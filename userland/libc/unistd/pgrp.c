// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <signal.h>
#include <sys/usage.h>
#include <unistd.h>

static pid_t own_group(pid_t pid) {
  if (0 == pid) {
    return getpid();
  }
  if (pid < 0) {
    errno = EINVAL;
    return -1;
  }
  if (pid != getpid() && 0 != kill(pid, 0) && ESRCH == errno) {
    return -1;
  }
  return pid;
}

pid_t getpgrp(void) {
  return getpid();
}
pid_t getpgid(pid_t pid) {
  return own_group(pid);
}
pid_t getsid(pid_t pid) {
  return own_group(pid);
}

static int leave_group(pid_t pid) {
  if (pid == getpid()) {
    RC_ERROR_TO_ERRNO(sa_group_detach(OD_SELF));
  }
  int process;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_process_from_pid(OD_SELF, pid, &process))) {
    RC_ERROR_TO_ERRNO(e);
  }
  e = sa_group_detach(process);
  close(process);
  RC_ERROR_TO_ERRNO(e);
}

int setpgid(pid_t pid, pid_t pgid) {
  if (pgid < 0) {
    errno = EINVAL;
    return -1;
  }
  pid_t target = own_group(pid);
  if (-1 == target) {
    return -1;
  }
  if (0 != pgid && pgid != target) {
    errno = EPERM;
    return -1;
  }
  return leave_group(target);
}

pid_t setsid(void) {
  if (-1 == leave_group(getpid())) {
    return -1;
  }
  return getpid();
}
