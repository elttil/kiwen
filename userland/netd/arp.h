// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETD_ARP_H
#define NETD_ARP_H
#include <stdbool.h>
#include <typedefs.h>

// Resolves `ip` to a MAC address, from the cache or by sending a request and
// reading nic for up to ~2s. Only before the RX pump starts: after that the
// pump owns nic, so use arp_send().
bool arp_resolve(u32 ip, u8 out_mac[6]);

// Sends `payload` in an ethernet frame to `next_hop`. Without a cached MAC it
// is queued until the ARP reply arrives, and dropped if none comes in ~2s.
// False only when it was neither sent nor queued.
bool arp_send(u32 next_hop, u16 ethertype, const void *payload, u16 length);
bool arp_lookup(u32 ip, u8 out_mac[6]);

void arp_handle(const u8 *payload, size_t len);

// A gratuitous ARP for netd_ip, so peers learn our MAC before they need it.
void arp_announce(void);

#endif // NETD_ARP_H
