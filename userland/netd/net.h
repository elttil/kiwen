// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETD_NET_H
#define NETD_NET_H
#include <fs_buffer.h>
#include <stdbool.h>
#include <sys/netproto.h>
#include <typedefs.h>

// IPv4 addresses are u32 in network byte order. Build them with IPV4(), never
// by shifting a number by hand: that gets the byte order backwards.
#define IPV4(a, b, c, d)                                                       \
  ((u32)(u8)(a) | ((u32)(u8)(b) << 8) | ((u32)(u8)(c) << 16) |                 \
   ((u32)(u8)(d) << 24))

// The largest MTU netd carries; a NIC reporting more is used at this.
#define NIC_MTU_MAX 9000

// Defined in netd.c.
extern int nic;
extern u8 nic_mac[6];
extern u32 nic_mtu;
extern u32 nic_offload;
extern bool rx_csum_valid;
extern u32 netd_ip;
extern u32 netd_gateway;
extern u32 netd_netmask;

// The buffer netd shares with the NIC, its `base` NULL when there is none.
// Slots 0..NIC_RX_SLOTS-1 receive; TX/header slot i is NIC_RX_SLOTS + i;
// the TX payload pool follows the TX slots.
extern size_t nic_slot_bytes;
extern size_t nic_payload_base_offset;
#define NIC_RX_SLOTS 32
#define NIC_TX_SLOTS 256
#define NIC_PAYLOAD_UNIT 4096
#define NIC_PAYLOAD_UNITS 2048
extern struct fs_buffer nic_buffer;

// True once the RX pump owns nic's incoming frames.
bool nic_pump_is_active(void);

// The libfsserver ctx_type of a socket's od; the ctx is the struct named.
enum {
  NET_CTX_TCP = 1, // struct tcp_socket
  NET_CTX_UDP,     // struct udp_socket
};

// `port` in host order.
struct net_addr net_addr_make(u32 ip, u16 port);

struct fs_server_request;
// The `n` bytes at `from` as `r`'s answer. `*out` is r->buf or r->out:
// copied into when the client named a buffer, else pointed at `from`, which
// must last until the request is answered.
void net_output(struct fs_server_request *r, void **out, const void *from,
                size_t n);

#endif // NETD_NET_H
