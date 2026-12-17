// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <log.h>
#include <string.h>

#include "arp.h"
#include "ethernet.h"
#include "ipv4.h"
#include "net.h"
#include "tcp.h"
#include "udp.h"

#define LOG(fmt, ...) logmsg("netd", fmt, ##__VA_ARGS__)

struct ipv4_header {
  u8 version_ihl;     // version (4 bits) << 4 | IHL (4 bits) - always
                      // 0x45 here (version 4, 5 32-bit words = no options)
  u8 dscp_ecn;        // unused, always 0
  u16 total_length;   // network order - header + payload
  u16 identification; // network order - 0, no fragmentation support
  u16 flags_fragment; // network order - 0, no fragmentation support
  u8 ttl;
  u8 protocol;
  u16 checksum; // network order, over this header only
  u32 src_ip;   // already network-byte-order (see net.h's IPV4())
  u32 dst_ip;   // already network-byte-order
} __attribute__((packed));

static u16 ipv4_checksum(const void *data, size_t byte_length) {
  const u8 *p = data;
  u64 sum = 0;
  for (; byte_length >= 4; byte_length -= 4, p += 4) {
    u32 w;
    memcpy(&w, p, 4);
    sum += w;
  }
  if (byte_length >= 2) {
    u16 w;
    memcpy(&w, p, 2);
    sum += w;
  }
  sum = (sum & 0xffffffffu) + (sum >> 32);
  sum = (sum & 0xffffffffu) + (sum >> 32);
  sum = (sum & 0xffffu) + (sum >> 16);
  sum = (sum & 0xffffu) + (sum >> 16);
  return (u16)~sum;
}

static bool ip_inside_subnet(u32 ip) {
  return (ip & netd_netmask) == (netd_ip & netd_netmask);
}

u32 ipv4_next_hop(u32 dst_ip) {
  return ip_inside_subnet(dst_ip) ? dst_ip : netd_gateway;
}

void ipv4_write_header(u8 *dst, u32 dst_ip, u8 protocol, u16 payload_length) {
  struct ipv4_header *hdr = (struct ipv4_header *)dst;
  hdr->version_ihl = (4 << 4) | 5;
  hdr->dscp_ecn = 0;
  hdr->total_length = htons((u16)(sizeof(*hdr) + payload_length));
  hdr->identification = 0;
  hdr->flags_fragment = 0;
  hdr->ttl = 64;
  hdr->protocol = protocol;
  hdr->checksum = 0;
  hdr->src_ip = netd_ip;
  hdr->dst_ip = dst_ip;
  hdr->checksum = ipv4_checksum(hdr, sizeof(*hdr));
}

bool ipv4_send(u32 dst_ip, u8 protocol, const void *payload, u16 length) {
  u32 next_hop = ipv4_next_hop(dst_ip);

  static u8 packet[NIC_MTU_MAX];
  if (length > nic_mtu - sizeof(struct ipv4_header)) {
    LOG("ipv4_send: payload too large (%u bytes)\n", length);
    return false;
  }

  ipv4_write_header(packet, dst_ip, protocol, length);
  memcpy(packet + sizeof(struct ipv4_header), payload, length);

  if (!arp_send(next_hop, ETHERTYPE_IPV4, packet,
                (u16)(sizeof(struct ipv4_header) + length))) {
    LOG("ipv4_send: no MAC for next hop\n");
    return false;
  }
  return true;
}

void ipv4_handle(const u8 *payload, size_t len) {
  if (len < sizeof(struct ipv4_header)) {
    LOG("ipv4_handle: dropped - too short (%lu bytes, need %lu)\n",
        (unsigned long)len, (unsigned long)sizeof(struct ipv4_header));
    return;
  }
  const struct ipv4_header *hdr = (const struct ipv4_header *)payload;

  u8 version = hdr->version_ihl >> 4;
  u8 ihl = hdr->version_ihl & 0xF;
  if (4 != version || 5 != ihl) {
    // Temporary diagnostic
    LOG("ipv4_handle: dropped - version=%d ihl=%d (want 4/5)\n", version, ihl);
    return;
  }

  if (0 != ipv4_checksum(hdr, sizeof(*hdr))) {
    // Temporary diagnostic
    LOG("ipv4_handle: dropped - bad checksum (header=%04x)\n", hdr->checksum);
    return;
  }

  u16 total_length = ntohs(hdr->total_length);
  if (total_length < sizeof(struct ipv4_header) || total_length > len) {
    // Temporary diagnostic
    LOG("ipv4_handle: dropped - bad total_length=%u (have %lu bytes)\n",
        total_length, (unsigned long)len);
    return;
  }

  const u8 *inner = payload + sizeof(struct ipv4_header);
  u16 inner_length = (u16)(total_length - sizeof(struct ipv4_header));

  switch (hdr->protocol) {
  case IPV4_PROTOCOL_TCP:
    tcp_handle(hdr->src_ip, hdr->dst_ip, inner, inner_length);
    break;
  case IPV4_PROTOCOL_UDP:
    udp_handle(hdr->src_ip, hdr->dst_ip, inner, inner_length);
    break;
  default:
    LOG("received IPv4 packet, unhandled protocol 0x%x\n", hdr->protocol);
    break;
  }
}
