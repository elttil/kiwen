// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

err_t __cloexec_set(int od, bool on);

int socket(int domain, int type, int protocol) {
  if (AF_INET != domain) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  const char *path;
  int expected;
  switch (type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) {
  case SOCK_STREAM:
    path = "/ipc/net/tcp";
    expected = IPPROTO_TCP;
    break;
  case SOCK_DGRAM:
    path = "/ipc/net/udp";
    expected = IPPROTO_UDP;
    break;
  default:
    errno = EPROTONOSUPPORT;
    return -1;
  }
  if (0 != protocol && expected != protocol) {
    errno = EPROTONOSUPPORT;
    return -1;
  }
  int fd = open(path, O_RDWR | ((type & SOCK_NONBLOCK) ? O_NONBLOCK : 0));
  // No netd in the mount table is a capability this process was not given.
  if (-1 == fd) {
    if (ENOENT == errno) {
      errno = EACCES;
    }
    return -1;
  }
  err_t e;
  if ((type & SOCK_CLOEXEC) && ERROR_SUCCESS != (e = __cloexec_set(fd, true))) {
    close(fd);
    errno = error_to_errno(e);
    return -1;
  }
  return fd;
}
