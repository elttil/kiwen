// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_NICPROTO_H
#define SYS_NICPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <typedefs.h>

// What a NIC driver answers over FS_OP_CTL. A READ or WRITE on the same
// connection is one ethernet frame.

// Answer: the 6-byte MAC address.
#define NIC_CTL_MAC 1
// Answer: a u32, the largest ethernet payload the NIC carries.
#define NIC_CTL_MTU 2

struct nic_ctl {
  u32 op;
};
_Static_assert(4 == sizeof(struct nic_ctl), "nic_ctl is ABI");

#ifdef __cplusplus
}
#endif
#endif // SYS_NICPROTO_H
