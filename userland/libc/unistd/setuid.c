// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <grp.h>
#include <unistd.h>

static int only_zero(long id) {
  if (0 != id) {
    errno = EPERM;
    return -1;
  }
  return 0;
}

int setuid(uid_t uid) {
  return only_zero(uid);
}
int seteuid(uid_t uid) {
  return only_zero(uid);
}
int setgid(gid_t gid) {
  return only_zero(gid);
}
int setegid(gid_t gid) {
  return only_zero(gid);
}

int setgroups(size_t size, const gid_t *list) {
  if (size > 1) {
    errno = EINVAL;
    return -1;
  }
  return (1 == size) ? only_zero(list[0]) : 0;
}

int getgroups(int size, gid_t list[]) {
  (void)list;
  if (size < 0) {
    errno = EINVAL;
    return -1;
  }
  return 0;
}
