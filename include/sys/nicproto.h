// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_NICPROTO_H
#define SYS_NICPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// What a NIC driver answers over FS_OP_CTL. Every frame read from or written
// to the same connection starts with struct nic_pkt_hdr.

// Answer: the 6-byte MAC address.
#define NIC_CTL_MAC 1
// Answer: a u32, the largest ethernet payload the NIC carries.
#define NIC_CTL_MTU 2
// Answer: a u32 bitmask of NIC_OFFLOAD_* the NIC supports.
#define NIC_CTL_OFFLOAD 3

#define NIC_OFFLOAD_TX_CSUM (1u << 0)
#define NIC_OFFLOAD_RX_CSUM (1u << 1)
#define NIC_OFFLOAD_TX_TSO4 (1u << 2)

#define NIC_PKT_F_NEEDS_CSUM 1
#define NIC_PKT_F_DATA_VALID 2

#define NIC_PKT_GSO_NONE 0
#define NIC_PKT_GSO_TCPV4 1

struct nic_ctl {
  u32 op;
};
_Static_assert(4 == sizeof(struct nic_ctl), "nic_ctl is ABI");

// Fields after frame_len match virtio_net_hdr verbatim so virtio_netd can
// point DMA descriptors at offset 4 without copying.
struct nic_pkt_hdr {
  u32 frame_len;
  u8 flags;
  u8 gso_type;
  u16 hdr_len;
  u16 gso_size;
  u16 csum_start;
  u16 csum_offset;
  u16 num_buffers;
};
_Static_assert(16 == sizeof(struct nic_pkt_hdr), "nic_pkt_hdr is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_NICPROTO_H
