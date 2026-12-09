// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "../sys/usage/usage_client.h"
#include <errno.h>
#include <signal.h>
#include <sys/usage.h>
#include <unistd.h>

// The caller alone when it is in no group.
static int signal_own_group(int sig) {
  int group;
  err_t e;
  if (ERROR_NO_GROUP == (e = sa_group_self(&group))) {
    return kill(getpid(), sig);
  }
  if (ERROR_SUCCESS != e) {
    RC_ERROR_TO_ERRNO(e);
  }
  e = sa_signal_send(group, sig);
  close(group);
  RC_ERROR_TO_ERRNO(e);
}

// A pid reaches only the caller and its descendants; -1 is the caller.
int kill(pid_t pid, int sig) {
  if (sig < 0 || sig >= NSIG) {
    errno = EINVAL;
    return -1;
  }
  pid_t self = getpid();
  if (0 == pid || -self == pid) {
    return signal_own_group(sig);
  }
  if (-1 == pid) {
    pid = self;
  }
  if (pid < 0) {
    errno = ESRCH;
    return -1;
  }
  int target;
  err_t e;
  if (ERROR_SUCCESS == (e = sa_process_from_pid(OD_SELF, pid, &target))) {
    e = sa_signal_send(target, sig);
    close(target);
    RC_ERROR_TO_ERRNO(e);
  }
  if (ERROR_TASK_NOT_FOUND != e) {
    RC_ERROR_TO_ERRNO(e);
  }
  struct usage_process p;
  bool found;
  // A process usaged cannot be asked about may exist.
  if (usage_client_process(pid, &p, &found) && !found) {
    errno = ESRCH;
    return -1;
  }
  errno = EPERM;
  return -1;
}
