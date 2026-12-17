// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETD_IPV4_H
#define NETD_IPV4_H
#include <stdbool.h>
#include <typedefs.h>

#define IPV4_PROTOCOL_TCP 0x06
#define IPV4_PROTOCOL_UDP 0x11

// False only when the packet was neither sent nor queued for ARP.
bool ipv4_send(u32 dst_ip, u8 protocol, const void *payload, u16 length);
u32 ipv4_next_hop(u32 dst_ip);
void ipv4_write_header(u8 *dst, u32 dst_ip, u8 protocol, u16 payload_length);

// Validates checksum/version/IHL, then dispatches by protocol field.
void ipv4_handle(const u8 *payload, size_t len);

#endif // NETD_IPV4_H
