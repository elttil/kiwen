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

struct virtio_net_config {
  u8 mac[6];
  u16 status;
  u16 max_virtqueue_pairs;
  u16 mtu;
};

#define VIRTIO_NET_F_MTU 3
#define VIRTIO_NET_F_MAC 5

static u8 mac[6];
// What a device that offers no VIRTIO_NET_F_MTU is taken to carry.
static u16 mtu = 1500;
// Each queue holds a buffer this size per descriptor.
#define VIRTIO_NETD_MTU_MAX 9000
#define ETHERNET_HEADER_BYTES 14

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
  ((VIRTIO_NETD_MTU_MAX + ETHERNET_HEADER_BYTES + 4095) / 4096 + 1)

// queue_min_buffer_size bytes per chain head: the header, then a copied
// frame.
static struct pci_dma tx_memory;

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
      if (cap < sizeof(u16)) {
        break;
      }
      u16 id;
      u8 *p;
      u32 len;
      if (!virtq_get_used(&recv, &id, &p, &len)) {
        break;
      }
      size_t n = rx_frame_len(len);
      if (n > cap - sizeof(u16)) {
        n = cap - sizeof(u16);
      }
      u8 *dst = (u8 *)r->buf + r->ranges[count].buffer_offset;
      u16 frame_len = (u16)n;
      memcpy(dst, &frame_len, sizeof(frame_len));
      memcpy(dst + sizeof(frame_len), p + sizeof(struct virtio_net_hdr), n);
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
  size_t n = rx_frame_len(len);
  if (n > r->count) {
    n = r->count;
  }
  u8 *frame = p + sizeof(struct virtio_net_hdr);
  if (r->buf) {
    memcpy(r->buf, frame, n);
  } else {
    r->buf = frame;
  }
  r->length = n;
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

static u32 frame_segments(const struct direct_buffer *b, u64 offset, u64 length,
                          struct segment *segments) {
  u32 n = 0;
  for (; length > 0;) {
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
    sa_assert_check(n < FRAME_RUNS_MAX);
    segments[n] = (struct segment){.address = address, .length = (u32)run};
    n++;
    offset += run;
    length -= run;
  }
  return n;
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
  if (n > frame_max()) {
    return ERROR_INVALID_ARGUMENT;
  }
  for (; 0 == send.num_free;) {
    tx_wait();
  }
  u16 head;
  sa_assert_check(virtq_pop_free(&send, &head));
  u8 *p = tx_slot(head);
  memset(p, 0, sizeof(struct virtio_net_hdr));
  memcpy(p + sizeof(struct virtio_net_hdr), frame, n);
  send.desc[head] = (struct virtq_desc){
      .addr = tx_slot_address(head),
      .len = sizeof(struct virtio_net_hdr) + n,
      .flags = 0,
  };
  tx_chains[head] = (struct tx_chain){.busy = true, .request = NULL};
  virtq_push(&send, head);
  send_pushed = true;
  return ERROR_SUCCESS;
}

static void tx_direct_frame(struct tx_request *t,
                            const struct segment *segments, u32 n) {
  for (; send.num_free < n + 1;) {
    tx_wait();
  }
  u16 head;
  sa_assert_check(virtq_pop_free(&send, &head));
  memset(tx_slot(head), 0, sizeof(struct virtio_net_hdr));
  send.desc[head] = (struct virtq_desc){
      .addr = tx_slot_address(head),
      .len = sizeof(struct virtio_net_hdr),
      .flags = VIRTQ_DESC_F_NEXT,
  };
  u16 previous = head;
  for (u32 i = 0; i < n; i++) {
    u16 id;
    sa_assert_check(virtq_pop_free(&send, &id));
    send.desc[previous].next = id;
    u16 flags = VIRTQ_DESC_F_NEXT;
    if (i + 1 == n) {
      flags = 0;
    }
    send.desc[id] = (struct virtq_desc){
        .addr = segments[i].address,
        .len = segments[i].length,
        .flags = flags,
    };
    previous = id;
  }
  tx_chains[head] = (struct tx_chain){.busy = true, .request = t};
  t->frames++;
  virtq_push(&send, head);
  send_pushed = true;
}

// One frame per range. tx_complete() answers once the device has sent them.
static err_t tx_direct(struct fs_server_request *r,
                       const struct fs_buf_range *ranges, size_t n) {
  tx_complete();
  const struct direct_buffer *b = r->buffer_ctx;
  struct tx_request *t = tx_request_take();
  // The extra frame keeps tx_wait() from answering before all are queued.
  *t = (struct tx_request){.request = r, .frames = 1};
  size_t done = 0;
  for (size_t i = 0; i < n; i++) {
    size_t length = ranges[i].length;
    if (0 == length) {
      break;
    }
    if (length > frame_max()) {
      break;
    }
    if (length > r->count - done) {
      break;
    }
    struct segment segments[FRAME_RUNS_MAX];
    u32 runs = frame_segments(b, ranges[i].buffer_offset, length, segments);
    tx_direct_frame(t, segments, runs);
    done += length;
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
    return tx_direct(r, &frame, 1);
  }
  TRY(tx_copy(r->buf, r->count));
  r->length = r->count;
  return ERROR_SUCCESS;
}

// One frame per range.
static err_t virtio_netd_write_bufv(struct fs_server_request *r) {
  if (r->buffer_ctx) {
    return tx_direct(r, r->ranges, r->range_count);
  }
  size_t done = 0;
  for (size_t i = 0; i < r->range_count; i++) {
    size_t n = r->ranges[i].length;
    if (n > r->count - done) {
      break;
    }
    err_t e = tx_copy((const u8 *)r->buf + r->ranges[i].buffer_offset, n);
    if (ERROR_SUCCESS != e) {
      if (0 == i) {
        return e;
      }
      break;
    }
    done += n;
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
                            VIRTIO_FEATURE(VIRTIO_NET_F_MTU),
                        &features)) {
    return 1;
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
