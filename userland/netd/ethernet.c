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

#define NIC_TX_BATCHES_MAX 64
#define NIC_TX_BATCH_FLUSH 128
#define NIC_TX_FRAMES_FLUSH 64

struct nic_tx_ref {
  void *ptr;
  void (*release)(void *);
};

// A write to the NIC whose reply nic_tx_reap() has not collected yet. Its TX
// slots and refs stay held until then.
struct nic_tx_batch {
  bool in_use;
  // Without a buffer only its reply_od is used.
  struct fs_buffer_request request;
  u16 slot_count;
  u16 slots[NIC_TX_BATCH_FLUSH];
  u16 ref_count;
  struct nic_tx_ref refs[NIC_TX_BATCH_FLUSH];
};

static bool nic_tx_in_use[NIC_TX_SLOTS];
static struct nic_tx_batch nic_batches[NIC_TX_BATCHES_MAX];
static size_t nic_tx_in_flight;
static int nic_tx_cursor;

_Static_assert(NIC_TX_BATCH_FLUSH <= FS_BUFV_MAX,
               "every queued range fits one writev");
static struct fs_buf_range nic_tx_queue[NIC_TX_BATCH_FLUSH];
static size_t nic_tx_queued;
static u16 nic_tx_queued_slots[NIC_TX_BATCH_FLUSH];
static u16 nic_tx_queued_slot_count;
static struct nic_tx_ref nic_tx_queued_refs[NIC_TX_BATCH_FLUSH];
static u16 nic_tx_queued_ref_count;

// Bitmap allocator for the TX payload pool at nic_payload_base_offset.
static u8 nic_payload_used[NIC_PAYLOAD_UNITS / 8];
static size_t nic_payload_cursor;

static bool payload_scan(size_t start, size_t end, size_t need,
                         size_t *out_first) {
  size_t run = 0;
  for (size_t i = start; i < end;) {
    if (0 == (i & 7) && i + 8 <= end && 0xff == nic_payload_used[i / 8]) {
      run = 0;
      i += 8;
      continue;
    }
    if (0 == (i & 7) && i + 8 <= end && 0 == nic_payload_used[i / 8] &&
        run + 8 < need) {
      run += 8;
      i += 8;
      continue;
    }
    run = (nic_payload_used[i / 8] & (1u << (i & 7))) ? 0 : run + 1;
    if (run == need) {
      size_t first = i + 1 - need;
      for (size_t u = first; u <= i; u++) {
        nic_payload_used[u / 8] |= (u8)(1u << (u & 7));
      }
      nic_payload_cursor = (i + 1 < NIC_PAYLOAD_UNITS) ? (i + 1) : 0;
      *out_first = first;
      return true;
    }
    i++;
  }
  return false;
}

bool ethernet_payload_alloc(size_t bytes, size_t *out_offset, u32 *out_units) {
  if (!nic_buffer.base || 0 == bytes) {
    return false;
  }
  size_t need = (bytes + NIC_PAYLOAD_UNIT - 1) / NIC_PAYLOAD_UNIT;
  if (need > NIC_PAYLOAD_UNITS) {
    return false;
  }
  size_t first;
  if (!payload_scan(nic_payload_cursor, NIC_PAYLOAD_UNITS, need, &first)) {
    size_t wrap_end = nic_payload_cursor + need - 1;
    if (wrap_end > NIC_PAYLOAD_UNITS) {
      wrap_end = NIC_PAYLOAD_UNITS;
    }
    if (!payload_scan(0, wrap_end, need, &first)) {
      return false;
    }
  }
  *out_offset = nic_payload_base_offset + first * NIC_PAYLOAD_UNIT;
  *out_units = (u32)need;
  return true;
}

void ethernet_payload_free(size_t offset, u32 units) {
  if (offset < nic_payload_base_offset || 0 == units) {
    return;
  }
  size_t first = (offset - nic_payload_base_offset) / NIC_PAYLOAD_UNIT;
  for (u32 u = 0; u < units; u++) {
    size_t idx = first + u;
    nic_payload_used[idx / 8] &= (u8) ~(1u << (idx & 7));
  }
}

size_t ethernet_tx_available(void) {
  return NIC_TX_SLOTS - nic_tx_in_flight;
}

static void nic_tx_slot_release(int slot) {
  nic_tx_in_use[slot] = false;
  nic_tx_in_flight--;
}

static void nic_tx_reap(int od) {
  for (int b = 0; b < NIC_TX_BATCHES_MAX; b++) {
    if (!nic_batches[b].in_use || nic_batches[b].request.reply_od != od) {
      continue;
    }
    struct nic_tx_batch *batch = &nic_batches[b];
    batch->in_use = false;
    for (u16 k = 0; k < batch->slot_count; k++) {
      nic_tx_slot_release(batch->slots[k]);
    }
    for (u16 k = 0; k < batch->ref_count; k++) {
      batch->refs[k].release(batch->refs[k].ptr);
    }
    if (nic_buffer.base) {
      size_t n;
      err_t e = fs_buffer_result(&batch->request, &n);
      if (ERROR_SUCCESS != e) {
        LOG("nic_tx_reap: fs_buffer_result failed: %s (%d)\n", error_name(e),
            e);
      } else if (n < batch->request.count) {
        LOG("nic_tx_reap: the NIC sent %lu of %lu bytes\n", (unsigned long)n,
            (unsigned long)batch->request.count);
      }
    } else if (-1 == write_result(batch->request.reply_od)) {
      LOG("nic_tx_reap: write_result failed: %s (errno %d)\n", strerror(errno),
          errno);
    }
    return;
  }
}

static int nic_tx_free(void) {
  if (nic_tx_in_flight >= NIC_TX_SLOTS) {
    return -1;
  }
  for (int k = 0; k < NIC_TX_SLOTS; k++) {
    int i = (nic_tx_cursor + k) % NIC_TX_SLOTS;
    if (!nic_tx_in_use[i]) {
      nic_tx_cursor = (i + 1) % NIC_TX_SLOTS;
      return i;
    }
  }
  return -1;
}

// False when the reply will never be collected: its reply od is closed and
// entry `i` stays free.
static bool nic_tx_watch(int i, struct fs_buffer_request pending) {
  int b = -1;
  for (int k = 0; k < NIC_TX_BATCHES_MAX; k++) {
    if (!nic_batches[k].in_use) {
      b = k;
      break;
    }
  }
  if (-1 == b || !fs_server_watch_od(pending.reply_od, nic_tx_reap)) {
    // Drops this TX's reply: unlike the RX watch, not fatal.
    LOG("ethernet: fs_server_watch_od failed for TX reap, dropping "
        "pending=%d\n",
        pending.reply_od);
    sa_close(pending.reply_od);
    return false;
  }
  nic_tx_in_use[i] = true;
  nic_tx_in_flight++;
  nic_batches[b] = (struct nic_tx_batch){
      .in_use = true,
      .request = pending,
      .slot_count = 1,
      .ref_count = 0,
  };
  nic_batches[b].slots[0] = (u16)i;
  return true;
}

u8 *ethernet_tx_scatter(const u8 dst_mac[6], const struct nic_pkt_hdr *hdr,
                        size_t hdr_payload_len, const struct fs_buf_range *segs,
                        size_t num_segs, void *const *refs,
                        void (*release_fn)(void *)) {
  if (!nic_buffer.base) {
    return NULL;
  }
  size_t head_len = sizeof(*hdr) + sizeof(struct eth_header) + hdr_payload_len;
  if (head_len > nic_slot_bytes || 1 + num_segs > NIC_TX_BATCH_FLUSH) {
    return NULL;
  }
  if (nic_tx_queued >= NIC_TX_FRAMES_FLUSH ||
      nic_tx_queued + 1 + num_segs > NIC_TX_BATCH_FLUSH ||
      nic_tx_queued_ref_count + num_segs > NIC_TX_BATCH_FLUSH) {
    ethernet_flush();
  }
  int slot = nic_tx_free();
  if (-1 == slot) {
    return NULL;
  }
  size_t at = (size_t)(NIC_RX_SLOTS + slot) * nic_slot_bytes;
  u8 *frame = nic_buffer.base + at;
  memcpy(frame, hdr, sizeof(*hdr));
  struct eth_header *eth = (struct eth_header *)(frame + sizeof(*hdr));
  memcpy(eth->dst, dst_mac, 6);
  memcpy(eth->src, nic_mac, 6);
  eth->ethertype = htons(ETHERTYPE_IPV4);

  nic_tx_in_use[slot] = true;
  nic_tx_in_flight++;
  nic_tx_queued_slots[nic_tx_queued_slot_count++] = (u16)slot;
  nic_tx_queue[nic_tx_queued++] =
      (struct fs_buf_range){.buffer_offset = at, .length = head_len};
  for (size_t k = 0; k < num_segs; k++) {
    nic_tx_queue[nic_tx_queued++] = segs[k];
    if (refs && refs[k] && release_fn) {
      nic_tx_queued_refs[nic_tx_queued_ref_count++] =
          (struct nic_tx_ref){.ptr = refs[k], .release = release_fn};
    }
  }
  return frame + sizeof(*hdr) + sizeof(struct eth_header);
}

void ethernet_send(const u8 dst_mac[6], u16 ethertype, const void *payload,
                   size_t payload_length) {
  static u8 local[sizeof(struct nic_pkt_hdr) + sizeof(struct eth_header) +
                  NIC_MTU_MAX];
  if (payload_length > nic_mtu) {
    LOG("ethernet_send: payload too large (%ld bytes)\n", (long)payload_length);
    return;
  }
  if (nic_buffer.base && nic_tx_queued + 1 > NIC_TX_BATCH_FLUSH) {
    ethernet_flush();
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
    nic_tx_in_use[i] = true;
    nic_tx_in_flight++;
    nic_tx_queued_slots[nic_tx_queued_slot_count++] = (u16)i;
    nic_tx_queue[nic_tx_queued++] =
        (struct fs_buf_range){.buffer_offset = at, .length = total};
    if (nic_tx_queued >= NIC_TX_FRAMES_FLUSH) {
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
  u16 slot_count = nic_tx_queued_slot_count;
  u16 ref_count = nic_tx_queued_ref_count;
  nic_tx_queued = 0;
  nic_tx_queued_slot_count = 0;
  nic_tx_queued_ref_count = 0;
  int b = -1;
  for (int k = 0; k < NIC_TX_BATCHES_MAX; k++) {
    if (!nic_batches[k].in_use) {
      b = k;
      break;
    }
  }
  if (-1 == b) {
    LOG("ethernet_flush: %d TX batches in flight, dropping %lu ranges\n",
        NIC_TX_BATCHES_MAX, (unsigned long)queued);
    goto err_ethernet_flush;
  }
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
  nic_batches[b].in_use = true;
  nic_batches[b].request = request;
  nic_batches[b].slot_count = slot_count;
  memcpy(nic_batches[b].slots, nic_tx_queued_slots,
         slot_count * sizeof(nic_tx_queued_slots[0]));
  nic_batches[b].ref_count = ref_count;
  memcpy(nic_batches[b].refs, nic_tx_queued_refs,
         ref_count * sizeof(nic_tx_queued_refs[0]));
  return;
err_ethernet_flush:
  for (u16 k = 0; k < slot_count; k++) {
    nic_tx_slot_release(nic_tx_queued_slots[k]);
  }
  for (u16 k = 0; k < ref_count; k++) {
    nic_tx_queued_refs[k].release(nic_tx_queued_refs[k].ptr);
  }
}
