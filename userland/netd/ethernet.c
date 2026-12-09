// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <async_fs.h>
#include <errno.h>
#include <log.h>
#include <string.h>
#include <sys/uptime.h>
#include <unistd.h>

#include "arp.h"
#include "ethernet.h"
#include "fsserver.h"
#include "ipv4.h"
#include "net.h"

#define LOG(fmt, ...) logmsg("netd", fmt, ##__VA_ARGS__)

// Same switch as netd.c's NETD_HOP_LOGGING.
#define NETD_HOP_LOGGING 0

void ethernet_handle_frame(const u8 *frame, size_t len) {
  if (len < sizeof(struct eth_header)) {
    return;
  }
  const struct eth_header *eth = (const struct eth_header *)frame;
  const u8 *payload = frame + sizeof(struct eth_header);
  size_t payload_len = len - sizeof(struct eth_header);

  switch (ntohs(eth->ethertype)) {
  case ETHERTYPE_ARP:
    arp_handle(payload, payload_len);
    break;
  case ETHERTYPE_IPV4:
    ipv4_handle(payload, payload_len);
    break;
  default:
    // Not an error: plenty of real traffic is neither (802.1Q, IPv6, ...).
    break;
  }
}

// Transmits never wait for the NIC's reply; nic_tx_reap() collects it later.
struct nic_tx_request {
  bool in_use;
  int od;
  u64 request_id;
};
static struct nic_tx_request nic_tx_requests[NIC_TX_SLOTS];

// What holds each TX slot's frame: 2 + n is nic_tx_requests[n].
#define SLOT_FREE 0
#define SLOT_BATCHED 1
static u16 nic_tx_slots[NIC_TX_SLOTS];

// Frames built since the last ethernet_flush(), in the order they were sent.
static struct fs_buf_entry nic_tx_batch[NIC_TX_SLOTS];
static u16 nic_tx_batch_slots[NIC_TX_SLOTS];
static size_t nic_tx_batch_count;

static void nic_tx_reap(int od) {
  for (int r = 0; r < NIC_TX_SLOTS; r++) {
    if (!nic_tx_requests[r].in_use || nic_tx_requests[r].od != od) {
      continue;
    }
    ssize_t n = write_result(nic_tx_requests[r].request_id);
    if (-1 == n) {
      LOG("nic_tx_reap: write_result failed: %s (errno %d)\n", strerror(errno),
          errno);
    }
    nic_tx_requests[r].in_use = false;
    for (int i = 0; i < NIC_TX_SLOTS; i++) {
      if (2 + r == nic_tx_slots[i]) {
        nic_tx_slots[i] = SLOT_FREE;
      }
    }
    return;
  }
}

static int nic_tx_request_take(void) {
  for (int r = 0; r < NIC_TX_SLOTS; r++) {
    if (!nic_tx_requests[r].in_use) {
      return r;
    }
  }
  return -1;
}

// False when the reply will never be collected: `r` stays free.
static bool nic_tx_request_watch(int r, u64 request_id) {
  int pending = async_fs_pending_od(request_id);
  if (-1 == pending) {
    LOG("ethernet: no reply od right after sending\n");
    return false;
  }
  if (!fs_server_watch_od(pending, nic_tx_reap)) {
    // Leaks this TX's reply channel: unlike the RX watch, not fatal.
    LOG("ethernet: fs_server_watch_od failed for TX reap, leaking pending=%d\n",
        pending);
    return false;
  }
  nic_tx_requests[r] = (struct nic_tx_request){
      .in_use = true, .od = pending, .request_id = request_id};
  return true;
}

void ethernet_flush(void) {
  if (0 == nic_tx_batch_count) {
    return;
  }
  int r = nic_tx_request_take();
  u64 request_id;
  err_t e = (-1 == r) ? ERROR_EXHAUSTED
                      : pwritev_buf_async(nic, nic_tx_batch, nic_tx_batch_count,
                                          0, &request_id);
  if (ERROR_SUCCESS != e) {
    LOG("ethernet_flush: dropping %lu frames: %s (%d)\n",
        (unsigned long)nic_tx_batch_count, error_name(e), e);
  }
  bool held = ERROR_SUCCESS == e && nic_tx_request_watch(r, request_id);
  for (size_t i = 0; i < nic_tx_batch_count; i++) {
    nic_tx_slots[nic_tx_batch_slots[i]] = held ? (u16)(2 + r) : SLOT_FREE;
  }
  nic_tx_batch_count = 0;
}

void ethernet_send(const u8 dst_mac[6], u16 ethertype, const void *payload,
                   size_t payload_length) {
  static u8 local[NIC_MTU_MAX + sizeof(struct eth_header)];
  if (payload_length > nic_mtu) {
    LOG("ethernet_send: payload too large (%ld bytes)\n",
       (long)payload_length);
    return;
  }

  int slot = -1;
  for (int i = 0; nic_buffer_base && i < NIC_TX_SLOTS; i++) {
    if (SLOT_FREE == nic_tx_slots[i]) {
      slot = i;
      break;
    }
  }
  size_t at = (size_t)(NIC_RX_SLOTS + slot) * nic_slot_bytes;
  u8 *frame = (-1 != slot) ? nic_buffer_base + at : local;

  struct eth_header *eth = (struct eth_header *)frame;
  memcpy(eth->dst, dst_mac, 6);
  memcpy(eth->src, nic_mac, 6);
  eth->ethertype = htons(ethertype);
  memcpy(frame + sizeof(struct eth_header), payload, payload_length);
  size_t total = sizeof(struct eth_header) + payload_length;
#if NETD_HOP_LOGGING
  LOG("HOP netd->rtl8139d: t=%lu len=%lu\n", (unsigned long)uptime_ms(),
     (unsigned long)total);
#endif

  if (-1 != slot) {
    nic_tx_slots[slot] = SLOT_BATCHED;
    nic_tx_batch[nic_tx_batch_count] = (struct fs_buf_entry){
        .handle = nic_buffer, .buffer_offset = at, .length = total};
    nic_tx_batch_slots[nic_tx_batch_count++] = (u16)slot;
    // Nothing flushes for a caller that runs before the server loop does.
    if (!nic_pump_is_active()) {
      ethernet_flush();
    }
    return;
  }

  // Ahead of this frame on the wire, so ahead of it to the NIC.
  ethernet_flush();
  u64 request_id;
  if (-1 == write_async(nic, frame, total, &request_id)) {
    LOG("ethernet_send: write_async() failed: %s (errno %d)\n", strerror(errno),
        errno);
    return;
  }
  int r = nic_tx_request_take();
  if (-1 == r) {
    LOG("ethernet_send: no TX request free, leaking a reply od\n");
    return;
  }
  (void)nic_tx_request_watch(r, request_id);
}
