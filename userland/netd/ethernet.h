// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETD_ETHERNET_H
#define NETD_ETHERNET_H
#include <fs_buffer.h>
#include <stdbool.h>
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
// Allocates / frees contiguous NIC_PAYLOAD_UNIT slices inside nic_buffer.
bool ethernet_payload_alloc(size_t bytes, size_t *out_offset, u32 *out_units);
void ethernet_payload_free(size_t offset, u32 units);
// Queues one frame: hdr, an ethernet header, hdr_payload_len bytes the caller
// writes at the returned pointer, then segs. NULL when nothing was queued.
// release_fn(refs[k]) runs once the NIC is done with segs[k].
u8 *ethernet_tx_scatter(const u8 dst_mac[6], const struct nic_pkt_hdr *hdr,
                        size_t hdr_payload_len, const struct fs_buf_range *segs,
                        size_t num_segs, void *const *refs,
                        void (*release_fn)(void *));
size_t ethernet_tx_available(void);
// Sends the queued frames in one write.
void ethernet_flush(void);

#endif // NETD_ETHERNET_H
