// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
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

static err_t virtio_netd_ctl(int connection, const void *in, size_t in_len,
                             void *out, size_t out_max, size_t *out_len,
                             int *out_od, u64 request_id, int reply) {
  (void)connection;
  (void)out_od;
  (void)request_id;
  (void)reply;
  struct nic_ctl req;
  if (in_len < sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(&req, in, sizeof(req));
  if (NIC_CTL_MTU == req.op) {
    u32 answer = mtu;
    if (out_max < sizeof(answer)) {
      return ERROR_BUFFER_TOO_SMALL;
    }
    memcpy(out, &answer, sizeof(answer));
    *out_len = sizeof(answer);
    return ERROR_SUCCESS;
  }
  if (NIC_CTL_MAC != req.op) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (out_max < sizeof(mac)) {
    return ERROR_BUFFER_TOO_SMALL;
  }
  memcpy(out, mac, sizeof(mac));
  *out_len = sizeof(mac);
  return ERROR_SUCCESS;
}

static bool rx_read_pending = false;
static u64 rx_pending_request_id;
static int rx_pending_reply = -1;

static u32 rx_frame_len(u32 len) {
  if (len < sizeof(struct virtio_net_hdr)) {
    LOG("device used %u bytes, shorter than the %u-byte header\n", len,
        (unsigned)sizeof(struct virtio_net_hdr));
    virtio_device_fault(&v_ctx);
  }
  return len - sizeof(struct virtio_net_hdr);
}

// Copies the oldest received frame out and gives its buffer back.
static bool rx_take(void *buf, size_t count, size_t *out_len) {
  u16 id;
  u8 *p;
  u32 len;
  if (!virtq_get_used(&recv, &id, &p, &len)) {
    return false;
  }
  size_t n = rx_frame_len(len);
  if (n > count) {
    n = count;
  }
  memcpy(buf, p + sizeof(struct virtio_net_hdr), n);
  *out_len = n;
  virtq_push(&recv, id);
  virtq_kick(&recv);
  return true;
}

static bool virtio_netd_try_read(int connection, void *buf, size_t count,
                                 size_t *out_len) {
  (void)connection;
  return rx_take(buf, count, out_len);
}

static err_t virtio_netd_read(int connection, void *buf, size_t count,
                              size_t offset, size_t *out_len, u64 request_id,
                              int reply) {
  (void)connection;
  (void)offset;

  if (rx_take(buf, count, out_len)) {
    return ERROR_SUCCESS;
  }

  if (rx_read_pending) {
    LOG("virtio_netd_read: request_id=%lu reply=%d REJECTED already "
        "pending (existing request_id=%lu reply=%d)\n",
        (unsigned long)request_id, reply, (unsigned long)rx_pending_request_id,
        rx_pending_reply);
    return ERROR_GENERIC_TODO;
  }
  // The device interrupts only while a read waits on an empty ring. Looked
  // at again after enabling: a frame used in between raised nothing.
  virtq_set_interrupts(&recv, true);
  if (rx_take(buf, count, out_len)) {
    virtq_set_interrupts(&recv, false);
    return ERROR_SUCCESS;
  }
  rx_read_pending = true;
  rx_pending_request_id = request_id;
  rx_pending_reply = reply;
  return ERROR_READ_WOULD_BLOCK;
}

static err_t virtio_netd_write(int connection, const void *buf, size_t count,
                               size_t offset, size_t *out_len, u64 request_id,
                               int reply) {
  (void)connection;
  (void)offset;
  (void)request_id;
  (void)reply;
  if (count > queue_min_buffer_size - sizeof(struct virtio_net_hdr)) {
    return ERROR_INVALID_ARGUMENT;
  }
  virtq_refill(&send);
  u16 id;
  if (!virtq_pop_free(&send, &id)) {
    return ERROR_GENERIC_TODO;
  }
  u8 *p = virtq_get_address(&send, id);
  memset(p, 0, sizeof(struct virtio_net_hdr));
  memcpy(p + sizeof(struct virtio_net_hdr), buf, count);
  send.desc[id].len = sizeof(struct virtio_net_hdr) + count;
  virtq_push(&send, id);
  virtq_kick(&send);
  *out_len = count;
  return ERROR_SUCCESS;
}

// The rx queue's MSI-X interrupt, or -1 for INTx.
static int rx_irq = -1;
#define VIRTIO_NETD_RX_ENTRY 0

static void virtio_netd_rx_deliver(void) {
  u16 id;
  u8 *p;
  u32 len;
  if (rx_read_pending && virtq_get_used(&recv, &id, &p, &len)) {
    rx_read_pending = false;
    virtq_set_interrupts(&recv, false);
    fs_server_reply(rx_pending_request_id, rx_pending_reply, ERROR_SUCCESS,
                    p + sizeof(struct virtio_net_hdr), rx_frame_len(len), -1);
    virtq_push(&recv, id);
    virtq_kick(&recv);
  }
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
  (void)pci_irq_ack(&device);
}

static void virtio_netd_on_msi(int od) {
  pci_irq_watch(od, virtio_netd_on_msi);
  // Before the drain: a message raised between the drain and the ack is lost.
  (void)sa_irq_ack(od);
  virtio_netd_rx_deliver();
}

// Only after pci_open_interrupt(): an unhandled INTx line stays asserted.
static void virtio_netd_arm_irq(void) {
  if (-1 != rx_irq) {
    pci_irq_watch(rx_irq, virtio_netd_on_msi);
  } else {
    pci_irq_arm(&device, virtio_netd_on_irq);
  }
}

static const struct fs_server_ops virtio_netd_ops = {
    .open = NULL,
    .read = virtio_netd_read,
    .write = virtio_netd_write,
    .ctl = virtio_netd_ctl,
    .close = NULL,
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
  e = pci_open_msi(&device, VIRTIO_NETD_RX_ENTRY, &rx_irq);
  if (ERROR_SUCCESS == e) {
    // MSI-X is on from here, which turns INTx off: no falling back.
    if (!virtq_set_msix_entry(&v_ctx, 0, VIRTIO_NETD_RX_ENTRY)) {
      LOG("device refused MSI-X entry %d for rx\n", VIRTIO_NETD_RX_ENTRY);
      return 1;
    }
    LOG("rx on MSI-X entry %d\n", VIRTIO_NETD_RX_ENTRY);
  } else if (ERROR_OPERATION_NOT_SUPPORTED != e) {
    LOG("pci_open_msi failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (ERROR_SUCCESS != (e = virtq_init(&v_ctx, 0, &recv, queue_min_buffer_size,
                                       VIRTQ_DESC_F_WRITE))) {
    LOG("rx queue init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (ERROR_SUCCESS !=
      (e = virtq_init(&v_ctx, 1, &send, queue_min_buffer_size, 0))) {
    LOG("tx queue init failed: %s (%d)\n", error_name(e), e);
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
  if (-1 == rx_irq &&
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
  // netd is handed the writer; its requests arrive on the reader.
  int serve_reader, serve_writer;
  if (ERROR_SUCCESS != (e = sa_channel(&serve_reader, &serve_writer))) {
    LOG("channel failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  e = sa_ipc_send(nics, NULL, 0, &serve_writer, 1, NULL, TIMEOUT_IPC_DEFAULT);
  sa_close(serve_writer);
  if (ERROR_SUCCESS != e) {
    LOG("announcing on '%s' failed: %s (%d)\n", argv[2], error_name(e), e);
    return 1;
  }
  LOG("announced on '%s'\n", argv[2]);

  // Registers the first watch, so fs_server_run() needs no poll callback.
  virtio_netd_arm_irq();

  int server_channels[] = {serve_reader};
  fs_server_set_write_batching(true);
  fs_server_set_try_read(virtio_netd_try_read);
  fs_server_run(server_channels, 1, &virtio_netd_ops, NULL);
}
