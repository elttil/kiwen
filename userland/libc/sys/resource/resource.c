// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <string.h>
#include <sys/resource.h>

int getrlimit(int resource, struct rlimit *rlp) {
  if (resource < 0 || resource >= RLIMIT_NLIMITS) {
    errno = EINVAL;
    return -1;
  }
  rlp->rlim_cur = RLIM_INFINITY;
  rlp->rlim_max = RLIM_INFINITY;
  return 0;
}

int setrlimit(int resource, const struct rlimit *rlp) {
  if (resource < 0 || resource >= RLIMIT_NLIMITS ||
      rlp->rlim_cur > rlp->rlim_max) {
    errno = EINVAL;
    return -1;
  }
  if (RLIM_INFINITY != rlp->rlim_cur || RLIM_INFINITY != rlp->rlim_max) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

int getrusage(int who, struct rusage *usage) {
  if (RUSAGE_SELF != who && RUSAGE_CHILDREN != who) {
    errno = EINVAL;
    return -1;
  }
  memset(usage, 0, sizeof(*usage));
  return 0;
}
