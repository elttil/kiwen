// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_SELECT_H
#define SYS_SELECT_H
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/time.h>

#define FD_SETSIZE 1024
#define __NFDBITS (8 * (int)sizeof(unsigned long))

typedef struct {
  unsigned long fds_bits[FD_SETSIZE / __NFDBITS];
} fd_set;

#define FD_ZERO(set) __builtin_memset((set), 0, sizeof(fd_set))
#define FD_SET(fd, set)                                                        \
  ((set)->fds_bits[(fd) / __NFDBITS] |= (1UL << ((fd) % __NFDBITS)))
#define FD_CLR(fd, set)                                                        \
  ((set)->fds_bits[(fd) / __NFDBITS] &= ~(1UL << ((fd) % __NFDBITS)))
#define FD_ISSET(fd, set)                                                      \
  (0 != ((set)->fds_bits[(fd) / __NFDBITS] & (1UL << ((fd) % __NFDBITS))))

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
           struct timeval *timeout);

#ifdef __cplusplus
}
#endif
#endif // SYS_SELECT_H
