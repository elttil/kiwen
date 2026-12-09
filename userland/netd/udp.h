// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETD_UDP_H
#define NETD_UDP_H
#include <error.h>
#include <stdbool.h>
#include <sys/fsproto.h>
#include <typedefs.h>

// The libfsserver ctx of a datagram socket's od (NET_CTX_UDP).
struct udp_socket;

// An open of "udp": a socket with no local port and no peer yet.
err_t udp_socket_open(int flags, int *out_client, int *out_server);

// One datagram, cut to `count`; the sender is NET_CTL_RECVFROM's to report.
err_t udp_read(struct udp_socket *s, void *buf, size_t count, size_t *out_len,
               u64 request_id, int reply);
// To the peer connect() set; ERROR_DESTINATION_REQUIRED without one.
err_t udp_write(struct udp_socket *s, const void *buf, size_t count,
                size_t *out_len);
// The NET_CTL_* requests of sys/netproto.h.
err_t udp_ctl(struct udp_socket *s, const void *in, size_t in_len, void *out,
              size_t out_max, size_t *out_len, u64 request_id, int reply);

// netd.c's fs_server_ops.close.
void udp_close(struct udp_socket *s);

// `payload` is the UDP header plus data.
void udp_handle(u32 src_ip, u32 dst_ip, const u8 *payload, size_t len);

// Once per netd loop: publishes each socket's readiness for FS_OP_POLL.
void udp_poll(void);

#endif // NETD_UDP_H
