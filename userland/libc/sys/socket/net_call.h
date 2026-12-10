// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LIBC_NET_CALL_H
#define LIBC_NET_CALL_H
#include <netinet/in.h>
#include <stdbool.h>
#include <sys/netproto.h>
#include <sys/socket.h>

// The most bytes that may follow a struct net_ctl, or a struct net_addr in
// an answer. Above netd's largest datagram.
#define NET_PAYLOAD_MAX 2048

// The errno for a failed request to a socket's server.
int __net_errno(err_t e);

// One request to the socket's server. Returns the answer's length, or -1
// with errno. `out_fd` may be NULL if the answer carries no od.
int __net_call(int fd, const struct net_ctl *ctl, const void *payload,
               size_t payload_len, void *out, size_t out_max, int *out_fd);

// False with errno set if `addr` is not a struct sockaddr_in.
bool __net_addr_from(const struct sockaddr *addr, socklen_t addrlen,
                     struct net_addr *out);
// As accept() stores an address: truncated to *addrlen, which is then set
// to the full length. `addr` may be NULL.
void __net_addr_to(const struct net_addr *in, struct sockaddr *addr,
                   socklen_t *addrlen);

#endif // LIBC_NET_CALL_H
