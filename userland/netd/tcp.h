// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETD_TCP_H
#define NETD_TCP_H
#include <error.h>
#include <stdbool.h>
#include <sys/fsproto.h>
#include <typedefs.h>

// The libfsserver ctx of a stream socket's od (NET_CTX_TCP).
struct tcp_socket;

// An open of "tcp": a socket that is not yet bound, listening or connected.
err_t tcp_socket_open(int flags, int *out_client, int *out_server);

err_t tcp_read(struct tcp_socket *sock, void *buf, size_t count,
               size_t *out_len, u64 request_id, int reply);
err_t tcp_write(struct tcp_socket *sock, const void *buf, size_t count,
                size_t *out_len, u64 request_id, int reply);
// The NET_CTL_* requests of sys/netproto.h.
err_t tcp_ctl(struct tcp_socket *sock, const void *in, size_t in_len, void *out,
              size_t out_max, size_t *out_len, u64 request_id, int reply);

// netd.c's fs_server_ops.close. A connection outlives it to finish closing.
void tcp_close(struct tcp_socket *sock);

void tcp_handle(u32 src_ip, u32 dst_ip, const u8 *payload, size_t len);

// Once per netd_poll(): the only place queued data and deferred ACKs are sent,
// and where each connection's readiness reaches libfsserver.
void tcp_poll(void);

#endif // NETD_TCP_H
