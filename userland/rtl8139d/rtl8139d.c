// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// RTL8139 NIC driver. Registers are reached through BAR1, the MMIO alias of
// the register block; BAR0 is the I/O-space copy.

#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/nicproto.h>
#include <sys/uptime.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libpci/pci_client.h"

#define LOG(fmt, ...) logmsg("rtl8139d", fmt, ##__VA_ARGS__)

#define RTL8139D_HOP_LOGGING 0

// A line every 50 received frames; each costs a serial write.
#define RTL8139D_HEARTBEAT_LOGGING 0

#define REG_MAC0 0x00
#define REG_TSD0 0x10  // transmit status, 4 registers (one per TX slot)
#define REG_TSAD0 0x20 // transmit start address, 4 registers
#define REG_RBSTART 0x30
#define REG_CMD 0x37
#define REG_CAPR 0x38
#define REG_IMR 0x3C
#define REG_ISR 0x3E
#define REG_RCR 0x44
#define REG_CONFIG1 0x52

#define CMD_RX_BUF_EMPTY (1 << 0)
#define CMD_TX_ENABLE (1 << 2)
#define CMD_RX_ENABLE (1 << 3)
#define CMD_RESET (1 << 4)

#define ISR_ROK (1 << 0)
#define ISR_TOK (1 << 2)

// Clear while the NIC owns a TX slot, set again once it has sent the frame.
#define TSD_OWN (1 << 13)

#define RX_STATUS_ROK (1 << 0)
#define RX_STATUS_FAE (1 << 1)
#define RX_STATUS_CRC (1 << 2)

// RCR's RBLEN encoding: 0 = 8K, 1 = 16K, 2 = 32K, 3 = 64K.
#define RX_CHOSEN_BUFFER 3
#define RX_BUFFER_SIZE ((u32)(8192 << RX_CHOSEN_BUFFER))
// The card writes up to 16 bytes past the ring for the last packet's
// header/CRC.
#define RX_BUFFER_PAD 16
#define RX_PACKET_MAX 2048
#define RX_SLOT_MAX (sizeof(struct nic_pkt_hdr) + RX_PACKET_MAX)

#define TX_BUFFER_SIZE 0x1000
#define TX_BUFFER_COUNT 4

static struct pci_device device;
static volatile u8 *regs;

static struct pci_dma rx_buf;
static struct pci_dma tx_buf[TX_BUFFER_COUNT];
static int tx_next = 0;
static u16 rx_offset = 0;

static u8 mac[6];

static u8 reg_read8(u32 off) {
  return regs[off];
}
static void reg_write8(u32 off, u8 v) {
  regs[off] = v;
}
static u16 reg_read16(u32 off) {
  return *(volatile u16 *)(regs + off);
}
static void reg_write16(u32 off, u16 v) {
  *(volatile u16 *)(regs + off) = v;
}
static u32 reg_read32(u32 off) {
  return *(volatile u32 *)(regs + off);
}
static void reg_write32(u32 off, u32 v) {
  *(volatile u32 *)(regs + off) = v;
}

static void rtl8139_get_mac(u8 out[6]) {
  u32 low = *(volatile u32 *)(regs + REG_MAC0);
  u16 high = reg_read16(REG_MAC0 + 4);
  memcpy(out, &low, 4);
  memcpy(out + 4, &high, 2);
}

static void rtl8139_reset(void) {
  rx_offset = 0;

  reg_write8(REG_CMD, CMD_RESET);
  while (reg_read8(REG_CMD) & CMD_RESET) {
  }

  reg_write32(REG_RBSTART, (u32)rx_buf.device_addr);
  // Stays masked until rtl8139_arm_irq(): an unserviced level-triggered
  // interrupt storms forever, and the self-test polls REG_ISR by hand.
  reg_write16(REG_IMR, 0);
  reg_write8(REG_CMD, CMD_TX_ENABLE | CMD_RX_ENABLE);

  // Accept broadcast, multicast, physical match and all physical.
  u8 fifo_threshold = 0b111;
  u8 dma_burst = 0b111;
  u8 packet_accept = (1 << 1) | (1 << 2) | (1 << 3) | (1 << 4) | (1 << 5);
  u8 early_rx_threshold = 0b1111;
  reg_write32(REG_RCR, packet_accept | (RX_CHOSEN_BUFFER << 11) |
                           (fifo_threshold << 13) | (dma_burst << 8) |
                           ((u32)early_rx_threshold << 24));
}

// A slot must not be reused until TSD_OWN is set again: the NIC may still be
// DMAing out of it.
static int rtl8139_tx_acquire(void) {
  int slot = tx_next;

  u64 wait_start_ms = uptime_ms();
  while (!(reg_read32(REG_TSD0 + (u32)slot * 4) & TSD_OWN)) {
    if (uptime_ms() - wait_start_ms > 100) {
      LOG("rtl8139_tx_acquire: slot %d still owned by NIC after 100ms "
          "(TSD=%08x) - dropping this frame rather than corrupting it\n",
          slot, reg_read32(REG_TSD0 + (u32)slot * 4));
      return -1;
    }
  }
  return slot;
}

static void rtl8139_tx_kick(int slot, u16 len) {
  tx_next = (slot + 1) % TX_BUFFER_COUNT;
  reg_write32(REG_TSAD0 + (u32)slot * 4, (u32)tx_buf[slot].device_addr);
  reg_write32(REG_TSD0 + (u32)slot * 4, len);
}

static bool rtl8139_send(const u8 *data, u16 len) {
  if (len > TX_BUFFER_SIZE) {
    LOG("frame too large for one TX buffer (%u bytes)\n", len);
    return false;
  }
  int slot = rtl8139_tx_acquire();
  if (-1 == slot) {
    return false;
  }
  memcpy(tx_buf[slot].virt, data, len);
  rtl8139_tx_kick(slot, len);
  return true;
}

// A received frame satisfies the parked read, or waits in rx_queue; the
// oldest is dropped on overflow.

#define RX_QUEUE_CAPACITY 256
struct queued_frame {
  u8 data[RX_SLOT_MAX];
  u16 len;
};
static struct queued_frame rx_queue[RX_QUEUE_CAPACITY];
static int rx_queue_head = 0;
static int rx_queue_count = 0;

// The read waiting for a frame, NULL for none.
static struct fs_server_request *rx_pending;

static void rx_queue_push(const u8 *data, u16 len) {
  if (rx_queue_count >= RX_QUEUE_CAPACITY) {
    rx_queue_head = (rx_queue_head + 1) % RX_QUEUE_CAPACITY;
    rx_queue_count--;
  }
  int tail = (rx_queue_head + rx_queue_count) % RX_QUEUE_CAPACITY;
  u16 copy_len = len > RX_SLOT_MAX ? RX_SLOT_MAX : len;
  memcpy(rx_queue[tail].data, data, copy_len);
  rx_queue[tail].len = copy_len;
  rx_queue_count++;
}

// Puts `frame` in `r`'s answer. `frame` has to last until `r` is answered.
static void rx_fill(struct fs_server_request *r, const u8 *frame, u16 len) {
  size_t n = len > r->count ? r->count : len;
  if (r->buf) {
    memcpy(r->buf, frame, n);
  } else {
    r->buf = (void *)frame;
  }
  r->length = n;
}

static void relay_frame_to_client(const u8 *frame, u16 len) {
#if RTL8139D_HOP_LOGGING
  LOG("HOP rtl8139d<-hw: t=%lu len=%u pending=%d\n", (unsigned long)uptime_ms(),
      len, NULL != rx_pending);
#endif
  if (rx_pending) {
    struct fs_server_request *r = rx_pending;
    rx_pending = NULL;
    u16 copy_len = len > RX_SLOT_MAX ? RX_SLOT_MAX : len;
    rx_fill(r, frame, copy_len);
    fs_server_complete(r, ERROR_SUCCESS);
  } else {
    rx_queue_push(frame, len);
  }
}

static void on_frame_received(const u8 *frame, u16 len) {
  static u32 frames_seen = 0;
  frames_seen++;
  if (RTL8139D_HEARTBEAT_LOGGING && 0 == frames_seen % 50) {
    LOG("on_frame_received: heartbeat #%u queue_count=%d\n", frames_seen,
        rx_queue_count);
  }
  relay_frame_to_client(frame, len);
}

static void rtl8139_handle_rx(void) {
  while (!(reg_read8(REG_CMD) & CMD_RX_BUF_EMPTY)) {
    u32 ring_offset = rx_offset % RX_BUFFER_SIZE;
    u16 status = *(volatile u16 *)((u8 *)rx_buf.virt + ring_offset);
    u16 rx_size = *(volatile u16 *)((u8 *)rx_buf.virt + ring_offset + 2);

    bool error =
        (status & (RX_STATUS_FAE | RX_STATUS_CRC)) || !(status & RX_STATUS_ROK);
    if (error || rx_size < 4 || rx_size > RX_PACKET_MAX) {
      LOG("rx error (status=%04x size=%u) - resetting\n", status, rx_size);
      rtl8139_reset();
      return;
    }

    u16 frame_len = rx_size - 4; // strip the trailing CRC
    static u8 frame[RX_SLOT_MAX];
    struct nic_pkt_hdr hdr = {.frame_len = frame_len};
    memcpy(frame, &hdr, sizeof(hdr));
    u32 payload_offset = ring_offset + 4;
    if (payload_offset + frame_len > RX_BUFFER_SIZE) {
      u32 first = RX_BUFFER_SIZE - payload_offset;
      memcpy(frame + sizeof(hdr), (u8 *)rx_buf.virt + payload_offset, first);
      memcpy(frame + sizeof(hdr) + first, rx_buf.virt, frame_len - first);
    } else {
      memcpy(frame + sizeof(hdr), (u8 *)rx_buf.virt + payload_offset,
             frame_len);
    }

    on_frame_received(frame, (u16)(sizeof(hdr) + frame_len));

    rx_offset = (u16)((rx_offset + rx_size + 4 + 3) & ~3);
    reg_write16(REG_CAPR, rx_offset - 0x10);
  }
}

// Bounded: a real network need not have this gateway.

static void rtl8139_on_irq(int od);

static void rtl8139_on_irq(int od) {
  (void)od;
  // Before the ack: the watch is one-shot, and an interrupt that arrives with
  // no listener is lost.
  pci_irq_arm(&device, rtl8139_on_irq);

  // Ack each snapshot before draining it: acking after would clear an ROK
  // raised during the drain and strand that frame.
  for (int drain = 0; drain < 16; drain++) {
    u16 isr = reg_read16(REG_ISR);
    if (!isr) {
      break;
    }
    reg_write16(REG_ISR, isr);
    if (isr & ISR_ROK) {
      rtl8139_handle_rx();
    }
  }

  // The ring, not ISR, says whether a frame is waiting.
  if (!(reg_read8(REG_CMD) & CMD_RX_BUF_EMPTY)) {
    rtl8139_handle_rx();
  }
  // Without the ack the od stays ready and the watch refires immediately.
  (void)pci_irq_ack(&device);
}

// Only after pci_open_interrupt(): unmasking with no handler for the line
// storms.
static void rtl8139_arm_irq(void) {
  pci_irq_arm(&device, rtl8139_on_irq);
  reg_write16(REG_IMR, ISR_ROK);
}

static err_t rtl8139d_ctl(struct fs_server_request *r) {
  struct nic_ctl req;
  if (r->count < sizeof(req)) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(&req, r->buf, sizeof(req));
  if (NIC_CTL_MTU == req.op) {
    u32 mtu = 1500;
    memcpy(r->out, &mtu, sizeof(mtu));
    r->length = sizeof(mtu);
    return ERROR_SUCCESS;
  }
  if (NIC_CTL_OFFLOAD == req.op) {
    u32 caps = 0;
    memcpy(r->out, &caps, sizeof(caps));
    r->length = sizeof(caps);
    return ERROR_SUCCESS;
  }
  if (NIC_CTL_MAC != req.op) {
    return ERROR_INVALID_ARGUMENT;
  }
  memcpy(r->out, mac, sizeof(mac));
  r->length = sizeof(mac);
  return ERROR_SUCCESS;
}

static err_t rtl8139d_read(struct fs_server_request *r) {
  if (rx_queue_count > 0) {
    // The slot keeps its bytes until a later frame is pushed, which happens
    // only after this request has been answered.
    struct queued_frame *f = &rx_queue[rx_queue_head];
    rx_fill(r, f->data, f->len);
    rx_queue_head = (rx_queue_head + 1) % RX_QUEUE_CAPACITY;
    rx_queue_count--;
    return ERROR_SUCCESS;
  }
  if (rx_pending) {
    // One parked read at a time; a second would overwrite the first's state.
    LOG("rtl8139d_read: reply_od=%d REJECTED already pending (existing "
        "reply_od=%d)\n",
        r->reply_od, rx_pending->reply_od);
    return ERROR_GENERIC_TODO;
  }
  rx_pending = r;
  return ERROR_COMPLETES_LATER;
}

static err_t rtl8139d_write(struct fs_server_request *r) {
#if RTL8139D_HOP_LOGGING
  LOG("HOP rtl8139d dispatched netd write: t=%lu count=%lu\n",
      (unsigned long)uptime_ms(), (unsigned long)r->count);
#endif
  if (r->count < sizeof(struct nic_pkt_hdr)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct nic_pkt_hdr hdr;
  memcpy(&hdr, r->buf, sizeof(hdr));
  if (0 == hdr.frame_len || hdr.frame_len > TX_BUFFER_SIZE ||
      hdr.frame_len != r->count - sizeof(hdr)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!rtl8139_send((const u8 *)r->buf + sizeof(hdr), (u16)hdr.frame_len)) {
    return ERROR_GENERIC_TODO;
  }
  r->length = r->count;
  return ERROR_SUCCESS;
}

static err_t rtl8139d_write_bufv(struct fs_server_request *r) {
  size_t done = 0;
  for (size_t i = 0; i < r->range_count;) {
    size_t n = r->ranges[i].length;
    if (n < sizeof(struct nic_pkt_hdr) || n > r->count - done) {
      break;
    }
    const u8 *first = (const u8 *)r->buf + r->ranges[i].buffer_offset;
    struct nic_pkt_hdr hdr;
    memcpy(&hdr, first, sizeof(hdr));
    if (0 == hdr.frame_len || hdr.frame_len > TX_BUFFER_SIZE) {
      break;
    }
    size_t head_bytes = n - sizeof(hdr);
    if (head_bytes > hdr.frame_len) {
      break;
    }
    int slot = rtl8139_tx_acquire();
    if (-1 == slot) {
      break;
    }
    u8 *dst = tx_buf[slot].virt;
    memcpy(dst, first + sizeof(hdr), head_bytes);
    size_t got = head_bytes;
    size_t pkt_bytes = n;
    i++;
    for (; got < hdr.frame_len && i < r->range_count; i++) {
      size_t seg = r->ranges[i].length;
      if (0 == seg || seg > hdr.frame_len - got ||
          pkt_bytes + seg > r->count - done) {
        break;
      }
      memcpy(dst + got, (const u8 *)r->buf + r->ranges[i].buffer_offset, seg);
      got += seg;
      pkt_bytes += seg;
    }
    if (got != hdr.frame_len) {
      break;
    }
    rtl8139_tx_kick(slot, (u16)hdr.frame_len);
    done += pkt_bytes;
  }
  if (0 == done) {
    return ERROR_GENERIC_TODO;
  }
  r->length = done;
  return ERROR_SUCCESS;
}

static const struct fs_server_ops rtl8139d_ops = {
    .open = NULL,
    .read = rtl8139d_read,
    .write = rtl8139d_write,
    .write_bufv = rtl8139d_write_bufv,
    .ctl = rtl8139d_ctl,
    .close = NULL,
};

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: rtl8139d <pci-path> <nics-path>\n");
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }
  LOG("started for %s\n", argv[1]);

  if (ERROR_SUCCESS !=
      (e = pci_command_set(&device, PCI_COMMAND_BUS_MASTER, 0))) {
    LOG("bus-master enable failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  if (ERROR_SUCCESS != (e = pci_map_bar(&device, 1, (void **)&regs))) {
    LOG("failed to map BAR1: %s (%d)\n", error_name(e), e);
    return 1;
  }

  if (ERROR_SUCCESS !=
      (e = pci_dma_alloc(&device, RX_BUFFER_SIZE + RX_BUFFER_PAD,
                         PCI_DMA_LIMIT_32BIT, &rx_buf))) {
    LOG("rx pci_dma_alloc failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  for (int i = 0; i < TX_BUFFER_COUNT; i++) {
    if (ERROR_SUCCESS != (e = pci_dma_alloc(&device, TX_BUFFER_SIZE,
                                            PCI_DMA_LIMIT_32BIT, &tx_buf[i]))) {
      LOG("tx pci_dma_alloc failed: %s (%d)\n", error_name(e), e);
      return 1;
    }
  }

  // Before rtl8139_arm_irq() unmasks REG_IMR.
  if (ERROR_SUCCESS != (e = pci_open_interrupt(&device, NULL))) {
    LOG("failed to subscribe to interrupt: %s (%d)\n", error_name(e), e);
    return 1;
  }

  reg_write8(REG_CONFIG1, 0x0); // wake the device out of any low-power state
  rtl8139_reset();

  rtl8139_get_mac(mac);
  LOG("MAC address: %02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2],
      mac[3], mac[4], mac[5]);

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
  rtl8139_arm_irq();

  int server_channels[] = {serve_reader};
  fs_server_set_own_output(FS_OP_READ);
  // A batch of frames is larger than FS_DATA_MAX.
  fs_server_set_transfer_max(SIZE_MAX);
  fs_server_run(server_channels, 1, &rtl8139d_ops, NULL);
}
