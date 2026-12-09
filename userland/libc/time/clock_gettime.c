// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <mount_table.h>
#include <sys/uptime.h>
#include <time.h>
#include <unistd.h>

static bool clockd_realtime(struct timespec *tp) {
  int saved_errno = errno;
  int clock;
  const char *remainder;
  int resolved = mount_table_resolve("/ipc/clock", &clock, &remainder);
  errno = saved_errno;
  if (-1 == resolved) {
    return false;
  }
  if ('\0' != *remainder) {
    return false;
  }
  int reply;
  err_t e = sa_ipc_call(clock, NULL, 0, NULL, 0, &reply, 0);
  if (ERROR_SUCCESS != e) {
    return false;
  }
  u64 length;
  e = sa_ipc_recv(reply, tp, sizeof(*tp), &length, NULL, 0, NULL, 5000);
  close(reply);
  return ERROR_SUCCESS == e && sizeof(*tp) == length;
}

int clock_gettime(clockid_t clock_id, struct timespec *tp) {
  if (!tp) {
    errno = EINVAL;
    return -1;
  }
  if (CLOCK_REALTIME == clock_id && clockd_realtime(tp)) {
    return 0;
  }
  err_t e = sa_uptime(tp);
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  return 0;
}
