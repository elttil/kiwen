// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETD_ETHERNET_H
#define NETD_ETHERNET_H
#include <sys/nicproto.h>
#include <typedefs.h>

#define ETHERTYPE_ARP 0x0806
#define ETHERTYPE_IPV4 0x0800

struct eth_header {
  u8 dst[6];
  u8 src[6];
  u16 ethertype; // network byte order
} __attribute__((packed));

// `frame` carries no FCS: the driver strips it.
void ethernet_handle_frame(const u8 *frame, size_t len);

// No FCS and no minimum-size padding: the emulated NIC generates and requires
// neither. Do not add either without re-verifying against a real capture.
// Queued until ethernet_flush() when netd shares a buffer with the NIC.
void ethernet_send(const u8 dst_mac[6], u16 ethertype, const void *payload,
                   size_t payload_length);
size_t ethernet_tx_available(void);
// Sends the queued frames in one write.
void ethernet_flush(void);

#endif // NETD_ETHERNET_H
