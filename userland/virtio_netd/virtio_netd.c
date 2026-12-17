// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/irq.h>
#include <sys/nicproto.h>
#include <sys/random.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libpci/pci_client.h"
#include "../libvirtio/virtio.h"

#define LOG(fmt, ...) logmsg("virtio_netd", fmt, ##__VA_ARGS__)

struct pci_device device;

// If VIRTIO_NET_F_GUEST_TSO4, VIRTIO_NET_F_GUEST_TSO6 or
// VIRTIO_NET_F_GUEST_UFO are negotiated, the driver SHOULD populate the
// receive queue(s) with buffers of at least 65562 bytes.
//
// Otherwise, the driver SHOULD populate the receive queue(s) with
// buffers of at least 1526 bytes.
size_t queue_min_buffer_size = 1526;

struct virtio_net_hdr {
#define VIRTIO_NET_HDR_F_NEEDS_CSUM 1
#define VIRTIO_NET_HDR_F_DATA_VALID 2
#define VIRTIO_NET_HDR_F_RSC_INFO 4
  u8 flags;
#define VIRTIO_NET_HDR_GSO_NONE 0
#define VIRTIO_NET_HDR_GSO_TCPV4 1
#define VIRTIO_NET_HDR_GSO_UDP 3
#define VIRTIO_NET_HDR_GSO_TCPV6 4
#define VIRTIO_NET_HDR_GSO_ECN 0x80
  u8 gso_type;
  le16 hdr_len;
  le16 gso_size;
  le16 csum_start;
  le16 csum_offset;
  le16 num_buffers;
};
_Static_assert(sizeof(struct nic_pkt_hdr) -
                       offsetof(struct nic_pkt_hdr, flags) ==
                   sizeof(struct virtio_net_hdr),
               "nic_pkt_hdr tail must match virtio_net_hdr");

struct virtio_net_config {
  u8 mac[6];
  u16 status;
  u16 max_virtqueue_pairs;
  u16 mtu;
};

#define VIRTIO_NET_F_CSUM 0
#define VIRTIO_NET_F_GUEST_CSUM 1
#define VIRTIO_NET_F_MTU 3
#define VIRTIO_NET_F_MAC 5
#define VIRTIO_NET_F_HOST_TSO4 11

static u8 mac[6];
// What a device that offers no VIRTIO_NET_F_MTU is taken to carry.
static u16 mtu = 1500;
static u32 offload_caps;
static bool has_indirect;
// Each queue holds a buffer this size per descriptor.
#define VIRTIO_NETD_MTU_MAX 9000
#define VIRTIO_NETD_TSO_MAX 65535
#define ETHERNET_HEADER_BYTES 14
#define TX_INDIRECT_MAX 64

static struct virtio_ctx v_ctx;

// rx is queue 0 and tx queue 1; queue 2 is the control queue, which needs
// VIRTIO_NET_F_CTRL_VQ.
static struct virtq_ctx recv;
static struct virtq_ctx send;

// Kicked once per loop pass, not once per request.
static bool recv_pushed;
static bool send_pushed;

// tx_chains[] and tx_requests[] have an entry per descriptor.
#define TX_QUEUE_SIZE_MAX 256
// A page each, for a buffer whose pages the device reaches apart.
#define FRAME_RUNS_MAX                                                         \
  ((VIRTIO_NETD_TSO_MAX + ETHERNET_HEADER_BYTES +                              \
    sizeof(struct virtio_net_hdr) + 4095) /                                    \
       4096 +                                                                  \
   1)

// queue_min_buffer_size bytes per chain head: the header, then a copied
// frame.
static struct pci_dma tx_memory;
static struct pci_dma tx_indirect_dma;

struct tx_request {
  // NULL while free.
  struct fs_server_request *request;
  // Frames the device has not sent.
  u32 frames;
};
static struct tx_request tx_requests[TX_QUEUE_SIZE_MAX];

// Indexed by a chain's first descriptor.
struct tx_chain {
  bool busy;
  // NULL for a copied frame.
  struct tx_request *request;
};
static struct tx_chain tx_chains[TX_QUEUE_SIZE_MAX];

struct segment {
  u64 address;
  u32 length;
};

// addresses[i] is where the device reaches page i.
struct direct_buffer {
  int map;
  u64 pages;
  u64 addresses[];
};

static err_t virtio_netd_ctl(struct fs_server_request *r) {
  struct nic_ctl req;
  if (r->count < sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(&req, r->buf, sizeof(req));
  if (NIC_CTL_MTU == req.op) {
    u32 answer = mtu;
    memcpy(r->out, &answer, sizeof(answer));
    r->length = sizeof(answer);
    return ERROR_SUCCESS;
  }
  if (NIC_CTL_OFFLOAD == req.op) {
    memcpy(r->out, &offload_caps, sizeof(offload_caps));
    r->length = sizeof(offload_caps);
    return ERROR_SUCCESS;
  }
  if (NIC_CTL_MAC != req.op) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(r->out, mac, sizeof(mac));
  r->length = sizeof(mac);
  return ERROR_SUCCESS;
}

// The read waiting on an empty ring, NULL for none.
static struct fs_server_request *rx_pending;

static u32 rx_frame_len(u32 len) {
  if (len < sizeof(struct virtio_net_hdr)) {
    LOG("device used %u bytes, shorter than the %u-byte header\n", len,
        (unsigned)sizeof(struct virtio_net_hdr));
    virtio_device_fault(&v_ctx);
  }
  return len - sizeof(struct virtio_net_hdr);
}

// Answers `r` with the oldest received frame and gives its buffer back, false
// when there is none.
static bool rx_answer(struct fs_server_request *r) {
  if (r->ranges) {
    size_t count = 0;
    for (; count < r->range_count; count++) {
      size_t cap = r->ranges[count].length;
      if (cap < sizeof(struct nic_pkt_hdr)) {
        break;
      }
      u16 id;
      u8 *p;
      u32 len;
      if (!virtq_get_used(&recv, &id, &p, &len)) {
        break;
      }
      u32 flen = rx_frame_len(len);
      size_t copy = len;
      if (copy > cap - sizeof(u32)) {
        copy = cap - sizeof(u32);
        flen = (u32)(copy - sizeof(struct virtio_net_hdr));
      }
      u8 *dst = (u8 *)r->buf + r->ranges[count].buffer_offset;
      memcpy(dst, &flen, sizeof(flen));
      memcpy(dst + sizeof(flen), p, copy);
      virtq_push(&recv, id);
      recv_pushed = true;
    }
    if (0 == count) {
      return false;
    }
    r->length = count;
    fs_server_complete(r, ERROR_SUCCESS);
    return true;
  }
  u16 id;
  u8 *p;
  u32 len;
  if (!virtq_get_used(&recv, &id, &p, &len)) {
    return false;
  }
  if (r->count < sizeof(struct nic_pkt_hdr)) {
    virtq_push(&recv, id);
    recv_pushed = true;
    fs_server_complete(r, ERROR_INVALID_ARGUMENT);
    return true;
  }
  u32 flen = rx_frame_len(len);
  size_t copy = len;
  if (copy > r->count - sizeof(u32)) {
    copy = r->count - sizeof(u32);
    flen = (u32)(copy - sizeof(struct virtio_net_hdr));
  }
  static u8 rx_bounce[sizeof(u32) + VIRTIO_NETD_MTU_MAX +
                      ETHERNET_HEADER_BYTES + sizeof(struct virtio_net_hdr)];
  u8 *dst = r->buf ? (u8 *)r->buf : rx_bounce;
  memcpy(dst, &flen, sizeof(flen));
  memcpy(dst + sizeof(flen), p, copy);
  if (!r->buf) {
    r->buf = rx_bounce;
  }
  r->length = sizeof(flen) + copy;
  fs_server_complete(r, ERROR_SUCCESS);
  virtq_push(&recv, id);
  recv_pushed = true;
  return true;
}

// rx_answer() completes `r`, during this call or once a frame arrives.
static err_t virtio_netd_read(struct fs_server_request *r) {
  if (rx_answer(r)) {
    return ERROR_COMPLETES_LATER;
  }
  if (rx_pending) {
    LOG("virtio_netd_read: reply_od=%d REJECTED already pending "
        "(existing reply_od=%d)\n",
        r->reply_od, rx_pending->reply_od);
    return ERROR_GENERIC_TODO;
  }
  // The device interrupts only while a read waits on an empty ring. Looked
  // at again after enabling: a frame used in between raised nothing.
  virtq_set_interrupts(&recv, true);
  if (rx_answer(r)) {
    virtq_set_interrupts(&recv, false);
    return ERROR_COMPLETES_LATER;
  }
  rx_pending = r;
  return ERROR_COMPLETES_LATER;
}

static void *virtio_netd_buffer_attached(int shm, size_t length) {
  u64 pages = ((u64)length + 4095) / 4096;
  struct direct_buffer *b =
      malloc(sizeof(*b) + pages * sizeof(b->addresses[0]));
  if (!b) {
    return NULL;
  }
  // NULL: frames from this buffer are copied.
  if (ERROR_SUCCESS != sa_pci_dma_map(device.od, shm, 0, length,
                                      PCI_DMA_LIMIT_64BIT, &b->map,
                                      b->addresses, pages)) {
    free(b);
    return NULL;
  }
  b->pages = pages;
  return b;
}

static void virtio_netd_buffer_detached(void *ctx) {
  struct direct_buffer *b = ctx;
  UNUSED(sa_close(b->map));
  free(b);
}

static bool frame_segments_append(const struct direct_buffer *b, u64 offset,
                                  u64 length, struct segment *segments,
                                  u32 *count, u32 cap) {
  for (; length > 0;) {
    if (*count >= cap) {
      return false;
    }
    u64 page = offset / 4096;
    u64 address = b->addresses[page] + offset % 4096;
    u64 run = 4096 - offset % 4096;
    for (; run < length && page + 1 < b->pages &&
           b->addresses[page + 1] == b->addresses[page] + 4096;) {
      page++;
      run += 4096;
    }
    if (run > length) {
      run = length;
    }
    segments[*count] = (struct segment){.address = address, .length = (u32)run};
    (*count)++;
    offset += run;
    length -= run;
  }
  return true;
}

static struct virtq_desc *tx_indirect_table(u16 head) {
  return (struct virtq_desc *)((u8 *)tx_indirect_dma.virt +
                               (size_t)head * TX_INDIRECT_MAX *
                                   sizeof(struct virtq_desc));
}

static u64 tx_indirect_addr(u16 head) {
  return tx_indirect_dma.device_addr +
         (u64)head * TX_INDIRECT_MAX * sizeof(struct virtq_desc);
}

static u8 *tx_slot(u16 head) {
  return (u8 *)tx_memory.virt + (size_t)head * queue_min_buffer_size;
}

static u64 tx_slot_address(u16 head) {
  return tx_memory.device_addr + (u64)head * queue_min_buffer_size;
}

static void chain_free(u16 id) {
  bool more;
  do {
    more = send.desc[id].flags & VIRTQ_DESC_F_NEXT;
    u16 next = send.desc[id].next;
    // Overwrites desc[id].next.
    virtq_add_free(&send, id);
    id = next;
  } while (more);
}

static void tx_complete(void) {
  u16 id;
  u32 length;
  for (; virtq_get_used_chain(&send, &id, &length);) {
    if (!tx_chains[id].busy) {
      LOG("device finished tx descriptor %u, which begins no frame\n", id);
      virtio_device_fault(&v_ctx);
    }
    struct tx_request *t = tx_chains[id].request;
    tx_chains[id] = (struct tx_chain){0};
    chain_free(id);
    if (!t) {
      continue;
    }
    t->frames--;
    if (0 == t->frames) {
      struct fs_server_request *r = t->request;
      t->request = NULL;
      fs_server_complete(r, ERROR_SUCCESS);
    }
  }
}

// The device starts on what it was given only once kicked.
static void tx_wait(void) {
  if (send_pushed) {
    send_pushed = false;
    virtq_kick(&send);
  }
  tx_complete();
}

static struct tx_request *tx_request_take(void) {
  for (;;) {
    for (size_t i = 0; i < send.queue_size; i++) {
      if (!tx_requests[i].request) {
        return &tx_requests[i];
      }
    }
    tx_wait();
  }
}

static size_t frame_max(void) {
  return queue_min_buffer_size - sizeof(struct virtio_net_hdr);
}

static err_t tx_copy(const u8 *frame, size_t n) {
  if (n < sizeof(struct nic_pkt_hdr)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct nic_pkt_hdr hdr;
  memcpy(&hdr, frame, sizeof(hdr));
  if (0 == hdr.frame_len || hdr.frame_len > frame_max() ||
      hdr.frame_len != n - sizeof(hdr)) {
    return ERROR_INVALID_ARGUMENT;
  }
  for (; 0 == send.num_free;) {
    tx_wait();
  }
  u16 head;
  sa_assert_check(virtq_pop_free(&send, &head));
  u8 *p = tx_slot(head);
  size_t wire = n - sizeof(u32);
  memcpy(p, frame + sizeof(u32), wire);
  send.desc[head] = (struct virtq_desc){
      .addr = tx_slot_address(head),
      .len = (u32)wire,
      .flags = 0,
  };
  tx_chains[head] = (struct tx_chain){.busy = true, .request = NULL};
  virtq_push(&send, head);
  send_pushed = true;
  return ERROR_SUCCESS;
}

static void tx_direct_frame(struct tx_request *t,
                            const struct segment *segments, u32 n) {
  u16 head;
  if (has_indirect && n > 1) {
    for (; 0 == send.num_free;) {
      tx_wait();
    }
    sa_assert_check(virtq_pop_free(&send, &head));
    struct virtq_desc *tbl = tx_indirect_table(head);
    for (u32 i = 0; i < n; i++) {
      tbl[i] = (struct virtq_desc){
          .addr = segments[i].address,
          .len = segments[i].length,
          .flags = (i + 1 < n) ? VIRTQ_DESC_F_NEXT : 0,
          .next = (u16)(i + 1),
      };
    }
    send.desc[head] = (struct virtq_desc){
        .addr = tx_indirect_addr(head),
        .len = n * (u32)sizeof(struct virtq_desc),
        .flags = VIRTQ_DESC_F_INDIRECT,
    };
  } else {
    for (; send.num_free < n;) {
      tx_wait();
    }
    sa_assert_check(virtq_pop_free(&send, &head));
    send.desc[head] = (struct virtq_desc){
        .addr = segments[0].address,
        .len = segments[0].length,
        .flags = (n > 1) ? VIRTQ_DESC_F_NEXT : 0,
    };
    u16 previous = head;
    for (u32 i = 1; i < n; i++) {
      u16 id;
      sa_assert_check(virtq_pop_free(&send, &id));
      send.desc[previous].next = id;
      send.desc[id] = (struct virtq_desc){
          .addr = segments[i].address,
          .len = segments[i].length,
          .flags = (i + 1 < n) ? VIRTQ_DESC_F_NEXT : 0,
      };
      previous = id;
    }
  }
  tx_chains[head] = (struct tx_chain){.busy = true, .request = t};
  t->frames++;
  virtq_push(&send, head);
  send_pushed = true;
}

// Each packet starts with a range carrying struct nic_pkt_hdr; any remaining
// bytes up to hdr.frame_len are gathered from subsequent ranges.
static err_t tx_direct(struct fs_server_request *r, const u8 *buf_base,
                       const struct fs_buf_range *ranges, size_t n) {
  tx_complete();
  const struct direct_buffer *b = r->buffer_ctx;
  struct tx_request *t = tx_request_take();
  // The extra frame keeps tx_wait() from answering before all are queued.
  *t = (struct tx_request){.request = r, .frames = 1};
  size_t max_frame = (offload_caps & NIC_OFFLOAD_TX_TSO4)
                         ? (VIRTIO_NETD_TSO_MAX + ETHERNET_HEADER_BYTES)
                         : frame_max();
  u32 seg_cap = has_indirect ? TX_INDIRECT_MAX : (u32)send.queue_size;
  if (seg_cap > TX_INDIRECT_MAX) {
    seg_cap = TX_INDIRECT_MAX;
  }
  size_t done = 0;
  for (size_t i = 0; i < n;) {
    size_t length = ranges[i].length;
    if (length < sizeof(struct nic_pkt_hdr) || length > r->count - done) {
      break;
    }
    struct nic_pkt_hdr hdr;
    memcpy(&hdr, buf_base + ranges[i].buffer_offset, sizeof(hdr));
    if (0 == hdr.frame_len || hdr.frame_len > max_frame) {
      break;
    }
    size_t head_frame = length - sizeof(hdr);
    if (head_frame > hdr.frame_len) {
      break;
    }
    struct segment segments[TX_INDIRECT_MAX];
    u32 seg_count = 0;
    if (!frame_segments_append(b, ranges[i].buffer_offset + sizeof(u32),
                               length - sizeof(u32), segments, &seg_count,
                               seg_cap)) {
      break;
    }
    size_t frame_got = head_frame;
    size_t pkt_bytes = length;
    i++;
    bool bad = false;
    for (; frame_got < hdr.frame_len && i < n; i++) {
      size_t seg = ranges[i].length;
      if (0 == seg || seg > hdr.frame_len - frame_got ||
          pkt_bytes + seg > r->count - done) {
        bad = true;
        break;
      }
      if (!frame_segments_append(b, ranges[i].buffer_offset, seg, segments,
                                 &seg_count, seg_cap)) {
        bad = true;
        break;
      }
      frame_got += seg;
      pkt_bytes += seg;
    }
    if (bad || frame_got != hdr.frame_len) {
      break;
    }
    tx_direct_frame(t, segments, seg_count);
    done += pkt_bytes;
  }
  t->frames--;
  if (0 == done) {
    t->request = NULL;
    return ERROR_INVALID_ARGUMENT;
  }
  r->length = done;
  if (0 == t->frames) {
    t->request = NULL;
    return ERROR_SUCCESS;
  }
  return ERROR_COMPLETES_LATER;
}

static err_t virtio_netd_write(struct fs_server_request *r) {
  if (r->buffer_ctx) {
    struct fs_buf_range frame = {.buffer_offset = r->buffer_offset,
                                 .length = r->count};
    return tx_direct(r, (const u8 *)r->buf - r->buffer_offset, &frame, 1);
  }
  TRY(tx_copy(r->buf, r->count));
  r->length = r->count;
  return ERROR_SUCCESS;
}

static err_t virtio_netd_write_bufv(struct fs_server_request *r) {
  if (r->buffer_ctx) {
    return tx_direct(r, (const u8 *)r->buf, r->ranges, r->range_count);
  }
  size_t done = 0;
  for (size_t i = 0; i < r->range_count;) {
    size_t n = r->ranges[i].length;
    if (n < sizeof(struct nic_pkt_hdr) || n > r->count - done) {
      break;
    }
    const u8 *first = (const u8 *)r->buf + r->ranges[i].buffer_offset;
    struct nic_pkt_hdr hdr;
    memcpy(&hdr, first, sizeof(hdr));
    if (0 == hdr.frame_len || hdr.frame_len > frame_max() ||
        n - sizeof(hdr) > hdr.frame_len) {
      break;
    }
    for (; 0 == send.num_free;) {
      tx_wait();
    }
    u16 head;
    sa_assert_check(virtq_pop_free(&send, &head));
    u8 *dst = tx_slot(head);
    size_t head_wire = n - sizeof(u32);
    memcpy(dst, first + sizeof(u32), head_wire);
    size_t got = n - sizeof(hdr);
    size_t pkt_bytes = n;
    i++;
    for (; got < hdr.frame_len && i < r->range_count; i++) {
      size_t seg = r->ranges[i].length;
      if (0 == seg || seg > hdr.frame_len - got ||
          pkt_bytes + seg > r->count - done) {
        break;
      }
      memcpy(dst + sizeof(struct virtio_net_hdr) + got,
             (const u8 *)r->buf + r->ranges[i].buffer_offset, seg);
      got += seg;
      pkt_bytes += seg;
    }
    if (got != hdr.frame_len) {
      virtq_add_free(&send, head);
      break;
    }
    send.desc[head] = (struct virtq_desc){
        .addr = tx_slot_address(head),
        .len = (u32)(sizeof(struct virtio_net_hdr) + hdr.frame_len),
        .flags = 0,
    };
    tx_chains[head] = (struct tx_chain){.busy = true, .request = NULL};
    virtq_push(&send, head);
    send_pushed = true;
    done += pkt_bytes;
  }
  if (0 == done) {
    return ERROR_INVALID_ARGUMENT;
  }
  r->length = done;
  return ERROR_SUCCESS;
}

// Both queues' MSI-X interrupt, or -1 for INTx.
static int queue_irq = -1;
#define VIRTIO_NETD_QUEUE_ENTRY 0

static void virtio_netd_rx_deliver(void) {
  struct fs_server_request *r = rx_pending;
  if (!r) {
    return;
  }
  if (!rx_answer(r)) {
    return;
  }
  rx_pending = NULL;
  virtq_set_interrupts(&recv, false);
}

static void virtio_netd_on_irq(int od) {
  (void)od;
  // Before the ISR read: the watch is one-shot, and an interrupt that arrives
  // with no listener is lost.
  pci_irq_arm(&device, virtio_netd_on_irq);

  // Read-to-clear, which deasserts INTx; a frame used after this raises it
  // again.
  (void)*v_ctx.isr_reg;

  virtio_netd_rx_deliver();
  tx_complete();
  (void)pci_irq_ack(&device);
}

static void virtio_netd_on_msi(int od) {
  pci_irq_watch(od, virtio_netd_on_msi);
  // Before the drain: a message raised between the drain and the ack is lost.
  (void)sa_irq_ack(od);
  virtio_netd_rx_deliver();
  tx_complete();
}

// Only after pci_open_interrupt(): an unhandled INTx line stays asserted.
static void virtio_netd_arm_irq(void) {
  if (-1 != queue_irq) {
    pci_irq_watch(queue_irq, virtio_netd_on_msi);
  } else {
    pci_irq_arm(&device, virtio_netd_on_irq);
  }
}

static const struct fs_server_ops virtio_netd_ops = {
    .open = NULL,
    .read = virtio_netd_read,
    .read_bufv = virtio_netd_read,
    .write = virtio_netd_write,
    .write_bufv = virtio_netd_write_bufv,
    .ctl = virtio_netd_ctl,
    .close = NULL,
    .buffer_attached = virtio_netd_buffer_attached,
    .buffer_detached = virtio_netd_buffer_detached,
};

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: virtio_netd <pci-path> <nics-path>\n");
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }
  LOG("started for %s\n", argv[1]);

  if (!virtio_init(&v_ctx, &device)) {
    LOG("virtio_init failed\n");
    return 1;
  }

  u64 features;
  if (!virtio_negotiate(&v_ctx, 0,
                        VIRTIO_FEATURE(VIRTIO_NET_F_MAC) |
                            VIRTIO_FEATURE(VIRTIO_NET_F_MTU) |
                            VIRTIO_FEATURE(VIRTIO_NET_F_CSUM) |
                            VIRTIO_FEATURE(VIRTIO_NET_F_GUEST_CSUM) |
                            VIRTIO_FEATURE(VIRTIO_NET_F_HOST_TSO4) |
                            VIRTIO_FEATURE(VIRTIO_F_INDIRECT_DESC),
                        &features)) {
    return 1;
  }
  has_indirect = 0 != (features & VIRTIO_FEATURE(VIRTIO_F_INDIRECT_DESC));
  if (features & VIRTIO_FEATURE(VIRTIO_NET_F_CSUM)) {
    offload_caps |= NIC_OFFLOAD_TX_CSUM;
    if (features & VIRTIO_FEATURE(VIRTIO_NET_F_HOST_TSO4)) {
      offload_caps |= NIC_OFFLOAD_TX_TSO4;
    }
  }
  if (features & VIRTIO_FEATURE(VIRTIO_NET_F_GUEST_CSUM)) {
    offload_caps |= NIC_OFFLOAD_RX_CSUM;
  }
  if (offload_caps || has_indirect) {
    LOG("offloads: 0x%x indirect=%d\n", offload_caps, has_indirect);
  }
  if (features & VIRTIO_FEATURE(VIRTIO_NET_F_MTU)) {
    virtio_read_device_cfg(&v_ctx, offsetof(struct virtio_net_config, mtu),
                           &mtu, sizeof(mtu));
    LOG("device MTU: %u\n", mtu);
    if (mtu < 68) {
      virtio_device_fault(&v_ctx);
    }
    if (mtu > VIRTIO_NETD_MTU_MAX) {
      mtu = VIRTIO_NETD_MTU_MAX;
    }
  } else {
    LOG("device offers no MTU, using %u\n", mtu);
  }
  queue_min_buffer_size =
      (size_t)mtu + ETHERNET_HEADER_BYTES + sizeof(struct virtio_net_hdr);

  printf("features: 0x%lx\n", (unsigned long)features);
  e = pci_open_msi(&device, VIRTIO_NETD_QUEUE_ENTRY, &queue_irq);
  if (ERROR_SUCCESS == e) {
    // MSI-X is on from here, which turns INTx off: no falling back.
    if (!virtq_set_msix_entry(&v_ctx, 0, VIRTIO_NETD_QUEUE_ENTRY)) {
      LOG("device refused MSI-X entry %d for rx\n", VIRTIO_NETD_QUEUE_ENTRY);
      return 1;
    }
    if (!virtq_set_msix_entry(&v_ctx, 1, VIRTIO_NETD_QUEUE_ENTRY)) {
      LOG("device refused MSI-X entry %d for tx\n", VIRTIO_NETD_QUEUE_ENTRY);
      return 1;
    }
    LOG("rx and tx on MSI-X entry %d\n", VIRTIO_NETD_QUEUE_ENTRY);
  } else if (ERROR_OPERATION_NOT_SUPPORTED != e) {
    LOG("pci_open_msi failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (ERROR_SUCCESS != (e = virtq_init(&v_ctx, 0, &recv, queue_min_buffer_size,
                                       VIRTQ_DESC_F_WRITE))) {
    LOG("rx queue init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  virtq_limit_size(&v_ctx, 1, TX_QUEUE_SIZE_MAX);
  if (ERROR_SUCCESS != (e = virtq_init_rings(&v_ctx, 1, &send))) {
    LOG("tx queue init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (send.queue_size < FRAME_RUNS_MAX + 1) {
    LOG("the device's tx queue holds %u descriptors, fewer than the %u of a "
        "frame\n",
        (unsigned)send.queue_size, (unsigned)(FRAME_RUNS_MAX + 1));
    return 1;
  }
  if (ERROR_SUCCESS !=
      (e = pci_dma_alloc(&device, send.queue_size * queue_min_buffer_size,
                         PCI_DMA_LIMIT_64BIT, &tx_memory))) {
    LOG("pci_dma_alloc failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (has_indirect) {
    size_t indirect_bytes =
        send.queue_size * TX_INDIRECT_MAX * sizeof(struct virtq_desc);
    if (ERROR_SUCCESS !=
        (e = pci_dma_alloc(&device, indirect_bytes, PCI_DMA_LIMIT_64BIT,
                           &tx_indirect_dma))) {
      LOG("indirect pci_dma_alloc failed: %s (%d) - using direct chains\n",
          error_name(e), e);
      has_indirect = false;
    }
  }

  for (u16 id; virtq_pop_free(&recv, &id);) {
    virtq_push(&recv, id);
  }

  if (features & VIRTIO_FEATURE(VIRTIO_NET_F_MAC)) {
    virtio_read_device_cfg(&v_ctx, offsetof(struct virtio_net_config, mac), mac,
                           sizeof(mac));
  } else {
    randomfill(mac, sizeof(mac));
    // Unicast (bit 0 clear), locally administered (bit 1 set).
    mac[0] = (mac[0] & ~0x01) | 0x02;
  }
  LOG("MAC address: %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2],
      mac[3], mac[4], mac[5]);

  // Before the first read enables device interrupts.
  if (-1 == queue_irq &&
      ERROR_SUCCESS != (e = pci_open_interrupt(&device, NULL))) {
    LOG("failed to subscribe to interrupt: %s (%d)\n", error_name(e), e);
    return 1;
  }
  virtio_driver_ok(&v_ctx);
  virtq_kick(&recv);

  int nics;
  if (-1 == mount_table_resolve(argv[2], &nics, NULL)) {
    LOG("'%s' not in our mount table\n", argv[2]);
    return 1;
  }
  // netd is handed the writer of a new channel; its requests arrive on the
  // reader.
  int serve_reader;
  if (ERROR_SUCCESS != (e = sa_ipc_call(nics, NULL, 0, NULL, 0, &serve_reader,
                                        TIMEOUT_IPC_DEFAULT))) {
    LOG("announcing on '%s' failed: %s (%d)\n", argv[2], error_name(e), e);
    return 1;
  }
  LOG("announced on '%s'\n", argv[2]);

  // Registers the first watch, so fs_server_wait() needs no timeout.
  virtio_netd_arm_irq();
  // Direct writes are answered from the tx interrupt.
  virtq_set_interrupts(&send, true);

  int server_channels[] = {serve_reader};
  fs_server_set_own_output(FS_OP_READ);
  // A batch of frames is larger than FS_DATA_MAX.
  fs_server_set_transfer_max(SIZE_MAX);
  if (!fs_server_init(server_channels, 1, &virtio_netd_ops)) {
    LOG("fs_server_init failed\n");
    return 1;
  }
  for (;;) {
    fs_server_wait(-1);
    fs_server_dispatch();
    if (recv_pushed) {
      recv_pushed = false;
      virtq_kick(&recv);
    }
    if (send_pushed) {
      send_pushed = false;
      virtq_kick(&send);
    }
  }
}
