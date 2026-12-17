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

// A frame handed to the NIC whose reply nic_tx_reap() has not collected yet.
// Entry i's frame is in TX slot i of the shared buffer, or, without one, was
// copied into its request. The frames of one flush share its request.
struct nic_tx {
  bool in_use;
  // Without a buffer only its reply_od is used. -1 while queued.
  struct fs_buffer_request request;
};
static struct nic_tx nic_tx[NIC_TX_SLOTS];
static size_t nic_tx_in_flight;
static int nic_tx_cursor;

#define NIC_TX_BATCH_FLUSH 64

_Static_assert(NIC_TX_SLOTS <= FS_BUFV_MAX,
               "every queued frame fits one write");
static struct fs_buf_range nic_tx_queue[NIC_TX_SLOTS];
static int nic_tx_queue_slot[NIC_TX_SLOTS];
static size_t nic_tx_queued;

size_t ethernet_tx_available(void) {
  return NIC_TX_SLOTS - nic_tx_in_flight;
}

static void nic_tx_reap(int od) {
  bool collected = false;
  for (int i = 0; i < NIC_TX_SLOTS; i++) {
    if (!nic_tx[i].in_use) {
      continue;
    }
    if (nic_tx[i].request.reply_od != od) {
      continue;
    }
    nic_tx[i].in_use = false;
    nic_tx_in_flight--;
    if (collected) {
      continue;
    }
    collected = true;
    if (nic_buffer.base) {
      size_t n;
      err_t e = fs_buffer_result(&nic_tx[i].request, &n);
      if (ERROR_SUCCESS != e) {
        LOG("nic_tx_reap: fs_buffer_result failed: %s (%d)\n", error_name(e),
            e);
      } else if (n < nic_tx[i].request.count) {
        LOG("nic_tx_reap: the NIC sent %lu of %lu bytes\n", (unsigned long)n,
            (unsigned long)nic_tx[i].request.count);
      }
    } else if (-1 == write_result(nic_tx[i].request.reply_od)) {
      LOG("nic_tx_reap: write_result failed: %s (errno %d)\n", strerror(errno),
          errno);
    }
  }
}

static int nic_tx_free(void) {
  if (nic_tx_in_flight >= NIC_TX_SLOTS) {
    return -1;
  }
  for (int k = 0; k < NIC_TX_SLOTS; k++) {
    int i = (nic_tx_cursor + k) % NIC_TX_SLOTS;
    if (!nic_tx[i].in_use) {
      nic_tx_cursor = (i + 1) % NIC_TX_SLOTS;
      return i;
    }
  }
  return -1;
}

// False when the reply will never be collected: its reply od is closed and
// entry `i` stays free.
static bool nic_tx_watch(int i, struct fs_buffer_request pending) {
  if (!fs_server_watch_od(pending.reply_od, nic_tx_reap)) {
    // Drops this TX's reply: unlike the RX watch, not fatal.
    LOG("ethernet: fs_server_watch_od failed for TX reap, dropping "
        "pending=%d\n",
        pending.reply_od);
    sa_close(pending.reply_od);
    return false;
  }
  nic_tx[i] = (struct nic_tx){.in_use = true, .request = pending};
  nic_tx_in_flight++;
  return true;
}

void ethernet_send(const u8 dst_mac[6], u16 ethertype, const void *payload,
                   size_t payload_length) {
  static u8 local[sizeof(struct nic_pkt_hdr) + sizeof(struct eth_header) +
                  NIC_MTU_MAX];
  if (payload_length > nic_mtu) {
    LOG("ethernet_send: payload too large (%ld bytes)\n", (long)payload_length);
    return;
  }
  int i = nic_tx_free();
  if (-1 == i) {
    LOG("ethernet_send: %d frames already in flight, dropping this one\n",
        NIC_TX_SLOTS);
    return;
  }
  size_t at = (size_t)(NIC_RX_SLOTS + i) * nic_slot_bytes;
  u8 *frame = nic_buffer.base ? (nic_buffer.base + at) : local;

  struct nic_pkt_hdr hdr = {
      .frame_len = (u32)(sizeof(struct eth_header) + payload_length),
  };
  memcpy(frame, &hdr, sizeof(hdr));
  struct eth_header *eth = (struct eth_header *)(frame + sizeof(hdr));
  memcpy(eth->dst, dst_mac, 6);
  memcpy(eth->src, nic_mac, 6);
  eth->ethertype = htons(ethertype);
  memcpy(frame + sizeof(hdr) + sizeof(struct eth_header), payload,
         payload_length);
  size_t total = sizeof(hdr) + sizeof(struct eth_header) + payload_length;
#if NETD_HOP_LOGGING
  LOG("HOP netd->rtl8139d: t=%lu len=%lu\n", (unsigned long)uptime_ms(),
      (unsigned long)total);
#endif

  if (nic_buffer.base) {
    nic_tx[i] = (struct nic_tx){.in_use = true, .request = {.reply_od = -1}};
    nic_tx_in_flight++;
    nic_tx_queue[nic_tx_queued] =
        (struct fs_buf_range){.buffer_offset = at, .length = total};
    nic_tx_queue_slot[nic_tx_queued] = i;
    nic_tx_queued++;
    if (nic_tx_queued >= NIC_TX_BATCH_FLUSH) {
      ethernet_flush();
    }
    return;
  }
  struct fs_buffer_request request;
  if (-1 == write_async(nic, frame, total, &request.reply_od)) {
    LOG("ethernet_send: write_async() failed: %s (errno %d)\n", strerror(errno),
        errno);
    return;
  }
  (void)nic_tx_watch(i, request);
}

void ethernet_flush(void) {
  if (0 == nic_tx_queued) {
    return;
  }
  size_t queued = nic_tx_queued;
  nic_tx_queued = 0;
  struct fs_buffer_request request;
  err_t e =
      fs_buffer_writev_async(&nic_buffer, nic_tx_queue, queued, 0, &request);
  if (ERROR_SUCCESS != e) {
    LOG("ethernet_flush: fs_buffer_writev_async() failed: %s (%d)\n",
        error_name(e), e);
    goto err_ethernet_flush;
  }
  if (!fs_server_watch_od(request.reply_od, nic_tx_reap)) {
    LOG("ethernet_flush: fs_server_watch_od failed for TX reap, dropping "
        "pending=%d\n",
        request.reply_od);
    sa_close(request.reply_od);
    goto err_ethernet_flush;
  }
  for (size_t q = 0; q < queued; q++) {
    nic_tx[nic_tx_queue_slot[q]].request = request;
  }
  return;
err_ethernet_flush:
  for (size_t q = 0; q < queued; q++) {
    nic_tx[nic_tx_queue_slot[q]].in_use = false;
    nic_tx_in_flight--;
  }
}
