// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef SYS_SOCKET_H
#define SYS_SOCKET_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <sys/types.h>
#include <typedefs.h>

// Sockets are netd's (sys/netproto.h): each call here is one request to it,
// and libc keeps nothing about a socket between calls.

typedef u32 socklen_t;
typedef u16 sa_family_t;

#define AF_UNSPEC 0
#define AF_INET 2
#define AF_INET6 3
#define PF_UNSPEC AF_UNSPEC
#define PF_INET AF_INET

#define SOCK_STREAM 1
#define SOCK_DGRAM 2
// In socket()'s type and accept4()'s flags.
#define SOCK_NONBLOCK 0x800
#define SOCK_CLOEXEC 0x80000

#define SOL_SOCKET 1
#define SO_REUSEADDR 2
#define SO_TYPE 3
#define SO_ERROR 4
#define SO_KEEPALIVE 9
#define SO_ACCEPTCONN 30

#define SHUT_RD 0
#define SHUT_WR 1
#define SHUT_RDWR 2

// Accepted and ignored: there is no SIGPIPE to suppress.
#define MSG_NOSIGNAL 0x4000

#define SOMAXCONN 128

struct sockaddr {
  sa_family_t sa_family;
  char sa_data[14];
};

struct sockaddr_storage {
  sa_family_t ss_family;
  char __ss_padding[118];
  u64 __ss_align;
};

int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr *addr, socklen_t addrlen);
int listen(int fd, int backlog);
int connect(int fd, const struct sockaddr *addr, socklen_t addrlen);
int accept(int fd, struct sockaddr *addr, socklen_t *addrlen);
int accept4(int fd, struct sockaddr *addr, socklen_t *addrlen, int flags);
int getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen);
int getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen);
int getsockopt(int fd, int level, int name, void *value, socklen_t *length);
int setsockopt(int fd, int level, int name, const void *value,
               socklen_t length);
int shutdown(int fd, int how);
// `flags` other than MSG_NOSIGNAL are EOPNOTSUPP.
ssize_t send(int fd, const void *buf, size_t length, int flags);
ssize_t recv(int fd, void *buf, size_t length, int flags);
ssize_t sendto(int fd, const void *buf, size_t length, int flags,
               const struct sockaddr *addr, socklen_t addrlen);
ssize_t recvfrom(int fd, void *buf, size_t length, int flags,
                 struct sockaddr *addr, socklen_t *addrlen);
// recvfrom() that waits `timeout` ms for a datagram, or without limit for
// TIMEOUT_IPC_FOREVER, then fails with ERROR_TIMEOUT. `addr` may be NULL.
// ERROR_ALREADY_CONNECTED on a stream socket.
err_t sa_recvfrom(int od, void *buf, size_t length, struct sockaddr *addr,
                  socklen_t *addrlen, u64 timeout, size_t *out_received);

#ifdef __cplusplus
}
#endif
#endif // SYS_SOCKET_H
