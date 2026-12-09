// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <sys/uptime.h>
#include <unistd.h>

int open_retry(const char *path, int flags, int timeout_ms, int retry_ms) {
  if (retry_ms < 1) {
    retry_ms = 1;
  }
  // Deadline-based, not attempt-counted. An attempt count passed as 3000
  // alongside a 20ms gap reads as "3 seconds, 20ms apart" and means sixty.
  u64 deadline = uptime_ms() + (u64)timeout_ms;
  for (;;) {
    int fd = open(path, flags);
    if (-1 != fd) {
      return fd;
    }
    if (uptime_ms() >= deadline) {
      break;
    }
    msleep(retry_ms);
  }
  errno = ETIMEDOUT;
  return -1;
}
