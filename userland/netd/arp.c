// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// ARP table, requests and replies, and packets waiting on a reply.

#include <arpa/inet.h>
#include <async_fs.h>
#include <fcntl.h>
#include <log.h>
#include <string.h>
#include <sys/ipc_control.h>
#include <sys/uptime.h>
#include <time.h>
#include <unistd.h>

#include "arp.h"
#include "ethernet.h"
#include "net.h"

#define LOG(fmt, ...) logmsg("netd", fmt, ##__VA_ARGS__)

#define ARP_HTYPE_ETHERNET 1
#define ARP_PTYPE_IPV4 0x0800
#define ARP_OP_REQUEST 1
#define ARP_OP_REPLY 2

struct arp_packet {
  u16 htype;
  u16 ptype;
  u8 hlen;
  u8 plen;
  u16 oper;
  u8 sender_mac[6];
  u32 sender_ip;
  u8 target_mac[6];
  u32 target_ip;
} __attribute__((packed));

#define ARP_TABLE_SIZE 10
struct arp_entry {
  bool in_use;
  u32 ip;
  u8 mac[6];
};
static struct arp_entry arp_table[ARP_TABLE_SIZE];

static struct arp_entry *arp_table_slot_to_use(void) {
  for (int i = 0; i < ARP_TABLE_SIZE; i++) {
    if (!arp_table[i].in_use) {
      return &arp_table[i];
    }
  }
  return &arp_table[0]; // table full - evict the oldest-ish entry
}

static bool arp_table_lookup(u32 ip, u8 out_mac[6]) {
  for (int i = 0; i < ARP_TABLE_SIZE; i++) {
    if (arp_table[i].in_use && arp_table[i].ip == ip) {
      memcpy(out_mac, arp_table[i].mac, 6);
      return true;
    }
  }
  return false;
}

static void arp_table_insert(u32 ip, const u8 mac[6]) {
  struct arp_entry *e = arp_table_slot_to_use();
  e->in_use = true;
  e->ip = ip;
  memcpy(e->mac, mac, 6);
}

static const u8 broadcast_mac[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
static const u8 zero_mac[6] = {0, 0, 0, 0, 0, 0};

static void arp_send_request(u32 ip) {
  struct arp_packet pkt;
  pkt.htype = htons(ARP_HTYPE_ETHERNET);
  pkt.ptype = htons(ARP_PTYPE_IPV4);
  pkt.hlen = 6;
  pkt.plen = 4;
  pkt.oper = htons(ARP_OP_REQUEST);
  memcpy(pkt.sender_mac, nic_mac, 6);
  pkt.sender_ip = netd_ip;
  memcpy(pkt.target_mac, zero_mac, 6);
  pkt.target_ip = ip;
  ethernet_send(broadcast_mac, ETHERTYPE_ARP, &pkt, sizeof(pkt));
}

// Packets waiting for a next hop's MAC while the RX pump runs, in the order
// arp_send() queued them. When full, the oldest is dropped for the newest.
#define ARP_PENDING_MAX 8
#define ARP_PENDING_BYTES NIC_MTU_MAX
#define ARP_PENDING_MS 2000
struct arp_pending {
  bool in_use;
  u32 ip;
  u16 ethertype;
  u16 length;
  u64 queued_ms;
  u64 seq;
  u8 payload[ARP_PENDING_BYTES];
};
static struct arp_pending arp_pending[ARP_PENDING_MAX];
static u64 arp_pending_seq;

static void arp_pending_expire(void) {
  u64 now = uptime_ms();
  for (int i = 0; i < ARP_PENDING_MAX; i++) {
    if (arp_pending[i].in_use &&
        now - arp_pending[i].queued_ms > ARP_PENDING_MS) {
      arp_pending[i].in_use = false;
    }
  }
}

static void arp_pending_flush(u32 ip, const u8 mac[6]) {
  arp_pending_expire();
  for (;;) {
    struct arp_pending *oldest = NULL;
    for (int i = 0; i < ARP_PENDING_MAX; i++) {
      struct arp_pending *p = &arp_pending[i];
      if (p->in_use && p->ip == ip && (!oldest || p->seq < oldest->seq)) {
        oldest = p;
      }
    }
    if (!oldest) {
      return;
    }
    oldest->in_use = false;
    ethernet_send(mac, oldest->ethertype, oldest->payload, oldest->length);
  }
}

void arp_announce(void) {
  arp_send_request(netd_ip);
}

void arp_handle(const u8 *payload, size_t len) {
  if (len < sizeof(struct arp_packet)) {
    return;
  }
  const struct arp_packet *pkt = (const struct arp_packet *)payload;
  if (ARP_HTYPE_ETHERNET != ntohs(pkt->htype) ||
      ARP_PTYPE_IPV4 != ntohs(pkt->ptype) || 6 != pkt->hlen || 4 != pkt->plen) {
    return;
  }

  u16 oper = ntohs(pkt->oper);
  if (ARP_OP_REQUEST == oper) {
    arp_table_insert(pkt->sender_ip, pkt->sender_mac);
    arp_pending_flush(pkt->sender_ip, pkt->sender_mac);
    if (netd_ip != pkt->target_ip) {
      return; // not asking about us
    }
    struct arp_packet reply;
    reply.htype = htons(ARP_HTYPE_ETHERNET);
    reply.ptype = htons(ARP_PTYPE_IPV4);
    reply.hlen = 6;
    reply.plen = 4;
    reply.oper = htons(ARP_OP_REPLY);
    memcpy(reply.sender_mac, nic_mac, 6);
    reply.sender_ip = netd_ip;
    memcpy(reply.target_mac, pkt->sender_mac, 6);
    reply.target_ip = pkt->sender_ip;
    ethernet_send(pkt->sender_mac, ETHERTYPE_ARP, &reply, sizeof(reply));
  } else if (ARP_OP_REPLY == oper) {
    arp_table_insert(pkt->sender_ip, pkt->sender_mac);
    arp_pending_flush(pkt->sender_ip, pkt->sender_mac);
  }
}

bool arp_resolve(u32 ip, u8 out_mac[6]) {
  if (arp_table_lookup(ip, out_mac)) {
    return true;
  }
  if (nic_pump_is_active()) {
    return false;
  }

  arp_send_request(ip);
  // netd_poll(), which flushes otherwise, does not run until the pump does.
  ethernet_flush();
  ipc_control(nic, IPC_CONTROL_SET_TIMEOUT, &(struct timespec){.tv_sec = 2});
  u64 start = uptime_ms();
  bool found = false;
  while (!found && (uptime_ms() - start) < 2000) {
    static u8 frame[2048];
    size_t got = 0;
    if (ERROR_SUCCESS != fs_read_once(nic, frame, sizeof(frame), 0, &got)) {
      break;
    }
    if (got >= sizeof(struct nic_pkt_hdr)) {
      struct nic_pkt_hdr hdr;
      memcpy(&hdr, frame, sizeof(hdr));
      if (0 < hdr.frame_len && hdr.frame_len <= got - sizeof(hdr)) {
        ethernet_handle_frame(frame + sizeof(hdr), hdr.frame_len);
      }
    }
    found = arp_table_lookup(ip, out_mac);
  }
  ipc_control(nic, IPC_CONTROL_SET_TIMEOUT, NULL);
  return found;
}

bool arp_lookup(u32 ip, u8 out_mac[6]) {
  return arp_table_lookup(ip, out_mac);
}

bool arp_send(u32 next_hop, u16 ethertype, const void *payload, u16 length) {
  u8 mac[6];
  if (arp_table_lookup(next_hop, mac) ||
      (!nic_pump_is_active() && arp_resolve(next_hop, mac))) {
    ethernet_send(mac, ethertype, payload, length);
    return true;
  }
  if (!nic_pump_is_active() || length > ARP_PENDING_BYTES) {
    return false;
  }

  arp_pending_expire();
  bool asked = false;
  struct arp_pending *slot = NULL;
  for (int i = 0; i < ARP_PENDING_MAX; i++) {
    struct arp_pending *p = &arp_pending[i];
    if (p->in_use && p->ip == next_hop) {
      asked = true;
    }
    if (!slot || (slot->in_use && (!p->in_use || p->seq < slot->seq))) {
      slot = p;
    }
  }
  slot->in_use = true;
  slot->ip = next_hop;
  slot->ethertype = ethertype;
  slot->length = length;
  slot->queued_ms = uptime_ms();
  slot->seq = ++arp_pending_seq;
  memcpy(slot->payload, payload, length);
  if (!asked) {
    arp_send_request(next_hop);
  }
  return true;
}
