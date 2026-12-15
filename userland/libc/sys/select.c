// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/select.h>

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
           struct timeval *timeout) {
  if (nfds < 0 || nfds > FD_SETSIZE) {
    errno = EINVAL;
    return -1;
  }

  int timeout_ms = -1;
  if (timeout) {
    if (timeout->tv_sec < 0 || timeout->tv_usec < 0 ||
        timeout->tv_usec >= 1000000) {
      errno = EINVAL;
      return -1;
    }
    timeout_ms =
        (int)(timeout->tv_sec * 1000 + (timeout->tv_usec + 999) / 1000);
  }

  struct pollfd *fds = NULL;
  int count = 0;
  if (nfds > 0) {
    fds = malloc(sizeof(struct pollfd) * (size_t)nfds);
    if (!fds) {
      errno = ENOMEM;
      return -1;
    }
  }
  for (int fd = 0; fd < nfds; fd++) {
    short events = 0;
    if (readfds && FD_ISSET(fd, readfds)) {
      events |= POLLIN;
    }
    if (writefds && FD_ISSET(fd, writefds)) {
      events |= POLLOUT;
    }
    if (exceptfds && FD_ISSET(fd, exceptfds)) {
      events |= POLLPRI;
    }
    if (events) {
      fds[count].fd = fd;
      fds[count].events = events;
      fds[count].revents = 0;
      count++;
    }
  }

  int rc = poll(fds, (nfds_t)count, timeout_ms);
  if (rc < 0) {
    free(fds);
    return -1;
  }

  for (int i = 0; i < count; i++) {
    if (fds[i].revents & POLLNVAL) {
      free(fds);
      errno = EBADF;
      return -1;
    }
  }

  if (readfds) {
    FD_ZERO(readfds);
  }
  if (writefds) {
    FD_ZERO(writefds);
  }
  if (exceptfds) {
    FD_ZERO(exceptfds);
  }
  int ready = 0;
  for (int i = 0; i < count; i++) {
    int fd = fds[i].fd;
    short r = fds[i].revents;
    if (readfds && (fds[i].events & POLLIN) &&
        (r & (POLLIN | POLLHUP | POLLERR))) {
      FD_SET(fd, readfds);
      ready++;
    }
    if (writefds && (fds[i].events & POLLOUT) && (r & (POLLOUT | POLLERR))) {
      FD_SET(fd, writefds);
      ready++;
    }
    if (exceptfds && (fds[i].events & POLLPRI) && (r & POLLPRI)) {
      FD_SET(fd, exceptfds);
      ready++;
    }
  }
  free(fds);
  return ready;
}
