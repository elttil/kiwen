// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Userspace EHCI driver: one controller, polled, high-speed devices only.
// Enumerates through hubs, takes the first USB mass-storage device (SCSI
// over Bulk-Only Transport, LUN 0), and registers the whole disk as
// argv[2] and each MBR/GPT partition 1-4 as argv[2] "p1".."p4". Each
// partition is its own channel, and every request on it is bounded to
// that partition's byte range.
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uptime.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libpci/pci_client.h"

#define LOG(fmt, ...) logmsg("usbd", fmt, ##__VA_ARGS__)

// --- EHCI registers ---

#define CAP_CAPLENGTH 0x00
#define CAP_HCSPARAMS 0x04
#define CAP_HCCPARAMS 0x08

#define OP_USBCMD 0x00
#define OP_USBSTS 0x04
#define OP_USBINTR 0x08
#define OP_CTRLDSSEGMENT 0x10
#define OP_PERIODICBASE 0x14
#define OP_ASYNCLISTADDR 0x18
#define OP_CONFIGFLAG 0x40
#define OP_PORTSC(i) (0x44 + 4 * (i))

#define CMD_RS (1u << 0)
#define CMD_HCRESET (1u << 1)
#define CMD_ASE (1u << 5)
#define CMD_IAAD (1u << 6)
#define CMD_ITC_8 (8u << 16)

#define STS_IAA (1u << 5)
#define STS_HALTED (1u << 12)

#define PORT_CCS (1u << 0)
#define PORT_CSC (1u << 1)
#define PORT_PE (1u << 2)
#define PORT_PEC (1u << 3)
#define PORT_OCC (1u << 5)
#define PORT_PR (1u << 8)
#define PORT_LS_MASK (3u << 10)
#define PORT_LS_K (1u << 10)
#define PORT_PP (1u << 12)
#define PORT_RW1C_BITS (PORT_CSC | PORT_PEC | PORT_OCC)

#define PTR_T 1u
#define LINK_QH (1u << 1)

#define TOK_ACTIVE (1u << 7)
#define TOK_HALTED (1u << 6)
#define TOK_PID_OUT (0u << 8)
#define TOK_PID_IN (1u << 8)
#define TOK_PID_SETUP (2u << 8)
#define TOK_CERR3 (3u << 10)
#define TOK_BYTES(n) ((u32)(n) << 16)
#define TOK_BYTES_LEFT(t) (((t) >> 16) & 0x7FFF)
#define TOK_DT (1u << 31)

#define QH_ADDR(a) ((u32)(a))
#define QH_EP(e) ((u32)(e) << 8)
#define QH_EPS_HIGH (2u << 12)
#define QH_DTC (1u << 14)
#define QH_H (1u << 15)
#define QH_MPS(m) ((u32)(m) << 16)
#define QH_RL(n) ((u32)(n) << 28)
#define QH_MULT1 (1u << 30)

struct qtd {
  volatile u32 next;
  volatile u32 alt_next;
  volatile u32 token;
  volatile u32 buf[5];
  volatile u32 buf_hi[5];
} __attribute__((aligned(32)));

struct qh {
  volatile u32 horiz;
  volatile u32 ep_char;
  volatile u32 ep_caps;
  volatile u32 cur_qtd;
  volatile u32 next_qtd;
  volatile u32 alt_qtd;
  volatile u32 token;
  volatile u32 buf[5];
  volatile u32 buf_hi[5];
} __attribute__((aligned(32)));

// --- USB ---

#define REQ_GET_STATUS 0
#define REQ_CLEAR_FEATURE 1
#define REQ_SET_FEATURE 3
#define REQ_SET_ADDRESS 5
#define REQ_GET_DESCRIPTOR 6
#define REQ_SET_CONFIGURATION 9

#define DESC_DEVICE 1
#define DESC_CONFIG 2
#define DESC_INTERFACE 4
#define DESC_ENDPOINT 5
#define DESC_HUB 0x29

#define FEAT_ENDPOINT_HALT 0
#define FEAT_PORT_RESET 4
#define FEAT_PORT_POWER 8
#define FEAT_C_PORT_CONNECTION 16
#define FEAT_C_PORT_RESET 20

#define PS_CONNECTION (1u << 0)
#define PS_ENABLE (1u << 1)
#define PS_HIGH_SPEED (1u << 10)
#define PC_RESET (1u << (16 + 4))

#define MAX_HUB_DEPTH 4

// --- DMA ---

// One SCSI command moves at most this much, so a bulk data stage is always
// a single qTD (5 pages from a page-aligned buffer) and a short packet can
// never spill the CSW into the next qTD's buffer.
#define DATA_BUF_SIZE (16 * 1024)
#define NUM_QH 32
#define NUM_QTD 4

struct dma_area {
  u8 data[DATA_BUF_SIZE]; // first, so page aligned
  struct qh qh[NUM_QH];
  struct qtd qtd[NUM_QTD];
  u8 setup[8];
  u8 cbw[32];
  u8 csw[16];
  u8 ctrl[512];
};

static struct pci_device device;
static struct pci_dma pool;
static struct dma_area *dma;
static u32 dma_segment; // upper 32 bits shared by every DMA address

static volatile u8 *cap;
static volatile u8 *op;
static int num_ports;
static bool port_power_control;

// Async ring in software order, ring[0] being the inert head.
static struct qh *ring[NUM_QH];
static int ring_len;
static int qh_used;
static u8 next_address = 1;

struct usb_dev {
  u8 addr;
  struct qh *ep0;
};

static struct {
  bool found;
  struct usb_dev dev;
  u8 iface;
  u8 in_ep, out_ep;
  struct qh *in, *out;
  u32 tag;
  u32 block_size;
  u64 blocks;
} disk;

struct partition {
  bool present;
  u64 start; // bytes
  u64 size;  // bytes
  int reader;
};

// [0] is the whole disk, [1..4] are partitions 1-4.
#define NUM_NODES 5
static struct partition nodes[NUM_NODES];

static u32 rd(u32 off) { return *(volatile u32 *)(op + off); }
static void wr(u32 off, u32 v) { *(volatile u32 *)(op + off) = v; }

static u64 phys_of(const volatile void *p) {
  return pool.device_addr + (u64)((const volatile u8 *)p - (u8 *)pool.virt);
}
static u32 lo(const volatile void *p) { return (u32)phys_of(p); }

static bool wait_reg(u32 off, u32 mask, u32 want, u32 timeout_ms) {
  u64 start = uptime_ms();
  while ((rd(off) & mask) != want) {
    if (uptime_ms() - start > timeout_ms) {
      return false;
    }
    msleep(1);
  }
  return true;
}

// --- Controller ---

static struct qh *qh_alloc(u32 ep_char) {
  if (qh_used >= NUM_QH) {
    LOG("out of QHs\n");
    return NULL;
  }
  struct qh *q = &dma->qh[qh_used++];
  memset((void *)q, 0, sizeof(*q));
  q->ep_char = ep_char;
  q->ep_caps = QH_MULT1;
  q->next_qtd = PTR_T;
  q->alt_qtd = PTR_T;
  for (int i = 0; i < 5; i++) {
    q->buf_hi[i] = dma_segment;
  }
  if (0 == ring_len) {
    q->horiz = lo(q) | LINK_QH;
    ring[ring_len++] = q;
    return q;
  }
  // Inserted right after the head: one pointer write makes it reachable.
  q->horiz = ring[0]->horiz;
  __sync_synchronize();
  ring[0]->horiz = lo(q) | LINK_QH;
  for (int i = ring_len; i > 1; i--) {
    ring[i] = ring[i - 1];
  }
  ring[1] = q;
  ring_len++;
  __sync_synchronize();
  return q;
}

// Takes q out of the schedule, waits for the controller to drop any cached
// copy, and puts it back with an idle overlay and data toggle 0.
static void qh_reset(struct qh *q) {
  int idx = -1;
  for (int i = 1; i < ring_len; i++) {
    if (ring[i] == q) {
      idx = i;
    }
  }
  if (-1 == idx) {
    return;
  }
  ring[idx - 1]->horiz = q->horiz;
  __sync_synchronize();
  wr(OP_USBSTS, STS_IAA);
  wr(OP_USBCMD, rd(OP_USBCMD) | CMD_IAAD);
  if (!wait_reg(OP_USBSTS, STS_IAA, STS_IAA, 100)) {
    LOG("async advance doorbell timed out\n");
  }
  wr(OP_USBSTS, STS_IAA);

  q->cur_qtd = 0;
  q->next_qtd = PTR_T;
  q->alt_qtd = PTR_T;
  q->token = 0;
  __sync_synchronize();
  ring[idx - 1]->horiz = lo(q) | LINK_QH;
  __sync_synchronize();
}

static bool ehci_init(void) {
  err_t e;
  if (ERROR_SUCCESS !=
      (e = pci_command_set(&device,
                           PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER |
                               PCI_COMMAND_INTERRUPT_DISABLE,
                           0))) {
    LOG("enabling memory space/bus mastering failed: %s (%d)\n", error_name(e),
        e);
    return false;
  }
  void *bar;
  if (ERROR_SUCCESS != (e = pci_map_bar(&device, 0, &bar))) {
    LOG("failed to map BAR0: %s (%d)\n", error_name(e), e);
    return false;
  }
  cap = bar;
  op = cap + cap[CAP_CAPLENGTH];
  u32 hcs = *(volatile u32 *)(cap + CAP_HCSPARAMS);
  u32 hcc = *(volatile u32 *)(cap + CAP_HCCPARAMS);
  num_ports = (int)(hcs & 0xF);
  port_power_control = (hcs >> 4) & 1;

  u64 limit = (hcc & 1) ? PCI_DMA_LIMIT_64BIT : PCI_DMA_LIMIT_32BIT;
  if (ERROR_SUCCESS !=
      (e = pci_dma_alloc(&device, sizeof(struct dma_area), limit, &pool))) {
    LOG("DMA allocation failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  dma = pool.virt;
  dma_segment = (u32)(pool.device_addr >> 32);
  if (dma_segment != (u32)((pool.device_addr + sizeof(struct dma_area) - 1) >> 32)) {
    LOG("DMA pool straddles a 4GiB boundary\n");
    return false;
  }
  bool addr64 = hcc & 1;
  if (dma_segment && !addr64) {
    LOG("DMA pool above 4GiB on a 32-bit controller\n");
    return false;
  }

  wr(OP_USBCMD, rd(OP_USBCMD) & ~CMD_RS);
  if (!wait_reg(OP_USBSTS, STS_HALTED, STS_HALTED, 50)) {
    LOG("controller did not halt\n");
    return false;
  }
  wr(OP_USBCMD, CMD_HCRESET);
  if (!wait_reg(OP_USBCMD, CMD_HCRESET, 0, 250)) {
    LOG("controller reset timed out\n");
    return false;
  }

  struct qh *head = qh_alloc(QH_H | QH_EPS_HIGH);
  head->token = TOK_HALTED;

  if (addr64) {
    wr(OP_CTRLDSSEGMENT, dma_segment);
  }
  wr(OP_USBINTR, 0);
  wr(OP_PERIODICBASE, 0);
  wr(OP_ASYNCLISTADDR, lo(head));
  wr(OP_USBCMD, CMD_ITC_8 | CMD_ASE | CMD_RS);
  if (!wait_reg(OP_USBSTS, STS_HALTED, 0, 50)) {
    LOG("controller did not start\n");
    return false;
  }
  wr(OP_CONFIGFLAG, 1);
  msleep(5);
  LOG("EHCI up, %d ports, %s addressing\n", num_ports,
      addr64 ? "64-bit" : "32-bit");
  return true;
}

// --- Transfers ---

static void qtd_fill(struct qtd *t, u32 pid, const volatile void *buf,
                     u32 len, bool toggle) {
  u64 p = buf ? phys_of(buf) : 0;
  t->next = PTR_T;
  t->alt_next = PTR_T;
  t->buf[0] = (u32)p;
  t->buf_hi[0] = dma_segment;
  for (int i = 1; i < 5; i++) {
    t->buf[i] = (u32)((p & ~0xFFFull) + (u64)i * 0x1000);
    t->buf_hi[i] = dma_segment;
  }
  t->token = TOK_ACTIVE | pid | TOK_CERR3 | TOK_BYTES(len) |
             (toggle ? TOK_DT : 0);
}

// What qh_run() returns when a qTD halted: a STALL or a bus error.
#define XFER_HALTED ERROR_GENERIC_TODO

// first..last must be consecutive entries of dma->qtd.
static err_t qh_run(struct qh *q, struct qtd *first, struct qtd *last,
                    u32 timeout_ms) {
  __sync_synchronize();
  q->next_qtd = lo(first);
  __sync_synchronize();

  u64 start = uptime_ms();
  for (;;) {
    if (!(last->token & TOK_ACTIVE)) {
      break;
    }
    bool halted = false;
    for (struct qtd *t = first; t <= last; t++) {
      if (t->token & TOK_HALTED) {
        halted = true;
      }
    }
    if (halted) {
      break;
    }
    u64 elapsed = uptime_ms() - start;
    if (elapsed > timeout_ms) {
      qh_reset(q);
      return ERROR_TIMEOUT;
    }
    // Spin for the first few ms: most transfers finish well inside that,
    // and a sleep costs at least a scheduler tick.
    if (elapsed > 4) {
      msleep(1);
    } else {
      __builtin_ia32_pause();
    }
  }
  for (struct qtd *t = first; t <= last; t++) {
    if (t->token & TOK_HALTED) {
      qh_reset(q);
      return XFER_HALTED;
    }
  }
  return ERROR_SUCCESS;
}

// *out_got is the bytes transferred in the data stage.
static err_t control(struct usb_dev *d, u8 type, u8 req, u16 value, u16 index,
                     u16 len, void *data, int *out_got) {
  if (len > sizeof(dma->ctrl)) {
    return ERROR_INVALID_ARGUMENT;
  }
  bool in = type & 0x80;
  u8 *s = dma->setup;
  s[0] = type;
  s[1] = req;
  s[2] = (u8)value;
  s[3] = (u8)(value >> 8);
  s[4] = (u8)index;
  s[5] = (u8)(index >> 8);
  s[6] = (u8)len;
  s[7] = (u8)(len >> 8);
  if (!in && len) {
    memcpy(dma->ctrl, data, len);
  }

  struct qtd *setup = &dma->qtd[0];
  struct qtd *data_td = &dma->qtd[1];
  struct qtd *status = len ? &dma->qtd[2] : &dma->qtd[1];
  qtd_fill(status, (in && len) ? TOK_PID_OUT : TOK_PID_IN, NULL, 0, true);
  if (len) {
    qtd_fill(data_td, in ? TOK_PID_IN : TOK_PID_OUT, dma->ctrl, len, true);
    data_td->next = lo(status);
    data_td->alt_next = lo(status);
  }
  qtd_fill(setup, TOK_PID_SETUP, dma->setup, 8, false);
  setup->next = lo(len ? data_td : status);

  err_t e;
  if (ERROR_SUCCESS != (e = qh_run(d->ep0, setup, status, 1000))) {
    return e;
  }
  int got = len ? (int)(len - TOK_BYTES_LEFT(data_td->token)) : 0;
  if (in && got > 0) {
    memcpy(data, dma->ctrl, (size_t)got);
  }
  ASSIGN_PTR(out_got, got);
  return ERROR_SUCCESS;
}

static err_t bulk(struct qh *q, bool in, volatile void *buf, u32 len,
                  u32 *out_done, u32 timeout_ms) {
  struct qtd *t = &dma->qtd[3];
  qtd_fill(t, in ? TOK_PID_IN : TOK_PID_OUT, buf, len, false);
  err_t r = qh_run(q, t, t, timeout_ms);
  if (out_done) {
    *out_done = len - TOK_BYTES_LEFT(t->token);
  }
  return r;
}

// --- Enumeration ---

static void enumerate_hub(struct usb_dev *hub, int depth);

static u16 le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 le32(const u8 *p) {
  return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}
static u64 le64(const u8 *p) { return le32(p) | (u64)le32(p + 4) << 32; }
static u32 be32(const u8 *p) {
  return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | (u32)p[3];
}

static struct qh *ep0_qh(u8 addr) {
  return qh_alloc(QH_ADDR(addr) | QH_EP(0) | QH_EPS_HIGH | QH_DTC |
                  QH_MPS(64) | QH_RL(4));
}

// A high-speed device has just come out of reset and answers at address 0.
static void attach_device(int depth) {
  static struct qh *addr0_qh;
  if (!addr0_qh && !(addr0_qh = ep0_qh(0))) {
    return;
  }
  struct usb_dev dev0 = {.addr = 0, .ep0 = addr0_qh};
  u8 dd[18];
  int got;
  err_t e;
  if (ERROR_SUCCESS != (e = control(&dev0, 0x80, REQ_GET_DESCRIPTOR,
                                    DESC_DEVICE << 8, 0, 8, dd, &got))) {
    LOG("device did not answer at address 0: %s (%d)\n", error_name(e), e);
    return;
  }
  if (got < 8) {
    LOG("device at address 0 sent a %d-byte descriptor\n", got);
    return;
  }
  u8 addr = next_address++;
  if (ERROR_SUCCESS !=
      (e = control(&dev0, 0x00, REQ_SET_ADDRESS, addr, 0, 0, NULL, NULL))) {
    LOG("SET_ADDRESS %d failed: %s (%d)\n", addr, error_name(e), e);
    return;
  }
  msleep(10);

  struct usb_dev d = {.addr = addr, .ep0 = ep0_qh(addr)};
  if (!d.ep0) {
    return;
  }
  if (ERROR_SUCCESS != (e = control(&d, 0x80, REQ_GET_DESCRIPTOR,
                                    DESC_DEVICE << 8, 0, 18, dd, &got))) {
    LOG("addr %d: device descriptor failed: %s (%d)\n", addr, error_name(e), e);
    return;
  }
  if (got < 18) {
    LOG("addr %d: device descriptor is %d bytes\n", addr, got);
    return;
  }
  u8 cfg[512];
  if (ERROR_SUCCESS != (e = control(&d, 0x80, REQ_GET_DESCRIPTOR,
                                    DESC_CONFIG << 8, 0, 9, cfg, &got))) {
    LOG("addr %d: config descriptor failed: %s (%d)\n", addr, error_name(e), e);
    return;
  }
  if (got < 9) {
    LOG("addr %d: config descriptor is %d bytes\n", addr, got);
    return;
  }
  u16 total = le16(cfg + 2);
  if (total > sizeof(cfg)) {
    total = sizeof(cfg);
  }
  int cfg_len;
  if (ERROR_SUCCESS !=
      (e = control(&d, 0x80, REQ_GET_DESCRIPTOR, DESC_CONFIG << 8, 0, total,
                   cfg, &cfg_len))) {
    LOG("addr %d: config descriptor failed: %s (%d)\n", addr, error_name(e), e);
    return;
  }
  if (cfg_len < 9) {
    LOG("addr %d: config descriptor is %d bytes\n", addr, cfg_len);
    return;
  }

  bool is_hub = 9 == dd[4];
  bool is_storage = false;
  bool in_bot = false;
  u8 iface = 0, in_ep = 0, out_ep = 0;
  for (int off = 0; off + 2 <= cfg_len && cfg[off] >= 2; off += cfg[off]) {
    const u8 *p = cfg + off;
    if (DESC_INTERFACE == p[1] && off + 9 <= cfg_len) {
      in_bot = false;
      if (0 != p[3]) {
        continue;
      }
      if (9 == p[5]) {
        is_hub = true;
      }
      if (!is_storage && 8 == p[5] && 6 == p[6] && 0x50 == p[7]) {
        in_bot = true;
        iface = p[2];
      }
    } else if (DESC_ENDPOINT == p[1] && in_bot && off + 7 <= cfg_len &&
               2 == (p[3] & 3)) {
      if (p[2] & 0x80) {
        in_ep = p[2];
      } else {
        out_ep = p[2];
      }
      is_storage = in_ep && out_ep;
    }
  }

  LOG("addr %d: %04x:%04x class %02x%s%s\n", addr, le16(dd + 8),
      le16(dd + 10), dd[4], is_hub ? " hub" : "",
      is_storage ? " mass-storage" : "");
  if (!is_hub && !(is_storage && !disk.found)) {
    return;
  }
  if (ERROR_SUCCESS != (e = control(&d, 0x00, REQ_SET_CONFIGURATION, cfg[5], 0,
                                    0, NULL, NULL))) {
    LOG("addr %d: SET_CONFIGURATION failed: %s (%d)\n", addr, error_name(e), e);
    return;
  }
  if (is_hub) {
    if (depth < MAX_HUB_DEPTH) {
      enumerate_hub(&d, depth + 1);
    }
    return;
  }

  disk.dev = d;
  disk.iface = iface;
  disk.in_ep = in_ep;
  disk.out_ep = out_ep;
  disk.in = qh_alloc(QH_ADDR(addr) | QH_EP(in_ep & 0xF) | QH_EPS_HIGH |
                     QH_MPS(512) | QH_RL(4));
  disk.out = qh_alloc(QH_ADDR(addr) | QH_EP(out_ep & 0xF) | QH_EPS_HIGH |
                      QH_MPS(512) | QH_RL(4));
  disk.found = disk.in && disk.out;
}

static u32 hub_port_status(struct usb_dev *hub, int port) {
  u8 b[4] = {0};
  int got;
  if (ERROR_SUCCESS !=
          control(hub, 0xA3, REQ_GET_STATUS, 0, (u16)port, 4, b, &got) ||
      got < 4) {
    return 0;
  }
  return le32(b);
}

static void hub_feature(struct usb_dev *hub, u8 req, u16 feature, int port) {
  (void)control(hub, 0x23, req, feature, (u16)port, 0, NULL, NULL);
}

static void enumerate_hub(struct usb_dev *hub, int depth) {
  u8 hd[9];
  int got;
  err_t e;
  if (ERROR_SUCCESS != (e = control(hub, 0xA0, REQ_GET_DESCRIPTOR,
                                    DESC_HUB << 8, 0, sizeof(hd), hd, &got))) {
    LOG("hub %d: hub descriptor failed: %s (%d)\n", hub->addr, error_name(e),
        e);
    return;
  }
  if (got < 7) {
    LOG("hub %d: hub descriptor is %d bytes\n", hub->addr, got);
    return;
  }
  int ports = hd[2];
  for (int p = 1; p <= ports; p++) {
    hub_feature(hub, REQ_SET_FEATURE, FEAT_PORT_POWER, p);
  }
  // bPwrOn2PwrGood is in 2ms units; the rest is connect debounce.
  msleep((u64)hd[5] * 2 + 200);

  for (int p = 1; p <= ports && !disk.found; p++) {
    if (!(hub_port_status(hub, p) & PS_CONNECTION)) {
      continue;
    }
    hub_feature(hub, REQ_SET_FEATURE, FEAT_PORT_RESET, p);
    u32 st = 0;
    u64 start = uptime_ms();
    while (!((st = hub_port_status(hub, p)) & PC_RESET) &&
           uptime_ms() - start < 500) {
      msleep(5);
    }
    hub_feature(hub, REQ_CLEAR_FEATURE, FEAT_C_PORT_RESET, p);
    hub_feature(hub, REQ_CLEAR_FEATURE, FEAT_C_PORT_CONNECTION, p);
    msleep(10);
    if (!(st & PS_ENABLE)) {
      LOG("hub %d port %d: did not enable after reset\n", hub->addr, p);
      continue;
    }
    if (!(st & PS_HIGH_SPEED)) {
      LOG("hub %d port %d: full/low-speed device, skipped\n", hub->addr, p);
      continue;
    }
    attach_device(depth);
  }
}

static void portsc_update(int port, u32 set, u32 clear) {
  u32 v = rd(OP_PORTSC(port));
  v &= ~(PORT_RW1C_BITS | clear);
  v |= set;
  wr(OP_PORTSC(port), v);
}

static void enumerate_root(void) {
  if (port_power_control) {
    for (int p = 0; p < num_ports; p++) {
      portsc_update(p, PORT_PP, 0);
    }
  }
  msleep(120);

  for (int p = 0; p < num_ports && !disk.found; p++) {
    u32 v = rd(OP_PORTSC(p));
    if (!(v & PORT_CCS)) {
      continue;
    }
    if ((v & PORT_LS_MASK) == PORT_LS_K) {
      LOG("root port %d: low-speed device, skipped\n", p + 1);
      continue;
    }
    portsc_update(p, PORT_PR, PORT_PE);
    msleep(50);
    portsc_update(p, 0, PORT_PR);
    if (!wait_reg(OP_PORTSC(p), PORT_PR, 0, 10)) {
      LOG("root port %d: reset did not complete\n", p + 1);
      continue;
    }
    msleep(10);
    v = rd(OP_PORTSC(p));
    wr(OP_PORTSC(p), v); // acknowledges whichever change bits are set
    if (!(v & PORT_PE)) {
      LOG("root port %d: full-speed device, skipped\n", p + 1);
      continue;
    }
    attach_device(0);
  }
}

// --- Bulk-Only Transport + SCSI ---

static void clear_halt(u8 ep, struct qh *q) {
  (void)control(&disk.dev, 0x02, REQ_CLEAR_FEATURE, FEAT_ENDPOINT_HALT, ep, 0,
                NULL, NULL);
  qh_reset(q);
}

static void bot_reset_recovery(void) {
  LOG("bulk-only reset recovery\n");
  (void)control(&disk.dev, 0x21, 0xFF, 0, disk.iface, 0, NULL, NULL);
  clear_halt(disk.in_ep, disk.in);
  clear_halt(disk.out_ep, disk.out);
}

// Data moves through dma->data.
static err_t bot_command(const u8 *cdb, u8 cdb_len, bool in, u32 len) {
  u8 *cbw = dma->cbw;
  memset(cbw, 0, 31);
  u32 tag = ++disk.tag;
  cbw[0] = 0x55, cbw[1] = 0x53, cbw[2] = 0x42, cbw[3] = 0x43; // "USBC"
  memcpy(cbw + 4, &tag, 4);
  memcpy(cbw + 8, &len, 4);
  cbw[12] = in ? 0x80 : 0;
  cbw[14] = cdb_len;
  memcpy(cbw + 15, cdb, cdb_len);

  err_t e;
  if (ERROR_SUCCESS != (e = bulk(disk.out, false, cbw, 31, NULL, 1000))) {
    bot_reset_recovery();
    return e;
  }
  if (len) {
    err_t r = bulk(in ? disk.in : disk.out, in, dma->data, len, NULL, 10000);
    if (XFER_HALTED == r) {
      clear_halt(in ? disk.in_ep : disk.out_ep, in ? disk.in : disk.out);
    } else if (ERROR_SUCCESS != r) {
      bot_reset_recovery();
      return r;
    }
  }
  err_t r = bulk(disk.in, true, dma->csw, 13, NULL, 10000);
  if (XFER_HALTED == r) {
    clear_halt(disk.in_ep, disk.in);
    r = bulk(disk.in, true, dma->csw, 13, NULL, 10000);
  }
  const u8 *csw = dma->csw;
  if (ERROR_SUCCESS != r || 0x53425355 != le32(csw) || tag != le32(csw + 4) ||
      2 == csw[12]) {
    bot_reset_recovery();
    return ERROR_SUCCESS != r ? r : ERROR_INVALID_FORMAT;
  }
  return 0 == csw[12] ? ERROR_SUCCESS : ERROR_GENERIC_TODO;
}

static void scsi_request_sense(void) {
  u8 cdb[6] = {0x03, 0, 0, 0, 18, 0};
  (void)bot_command(cdb, sizeof(cdb), true, 18);
}

static bool scsi_rw(bool write, u64 lba, u32 count) {
  u8 cdb[10] = {write ? 0x2A : 0x28,
                0,
                (u8)(lba >> 24),
                (u8)(lba >> 16),
                (u8)(lba >> 8),
                (u8)lba,
                0,
                (u8)(count >> 8),
                (u8)count,
                0};
  err_t e = ERROR_SUCCESS;
  for (int attempt = 0; attempt < 3; attempt++) {
    if (ERROR_SUCCESS ==
        (e = bot_command(cdb, sizeof(cdb), !write, count * disk.block_size))) {
      return true;
    }
    scsi_request_sense();
  }
  LOG("%s lba=%lu count=%u failed: %s (%d)\n", write ? "WRITE(10)" : "READ(10)",
      (unsigned long)lba, count, error_name(e), e);
  return false;
}

static bool scsi_init(void) {
  u8 inquiry[6] = {0x12, 0, 0, 0, 36, 0};
  if (ERROR_SUCCESS == bot_command(inquiry, sizeof(inquiry), true, 36)) {
    char vendor[9] = {0}, product[17] = {0};
    memcpy(vendor, dma->data + 8, 8);
    memcpy(product, dma->data + 16, 16);
    LOG("disk: '%s' '%s'\n", vendor, product);
  }

  u8 tur[6] = {0};
  for (int i = 0; i < 30; i++) {
    if (ERROR_SUCCESS == bot_command(tur, sizeof(tur), true, 0)) {
      break;
    }
    scsi_request_sense();
    msleep(100);
  }

  u8 capacity[10] = {0x25};
  err_t e = ERROR_SUCCESS;
  for (int i = 0; i < 5; i++) {
    if (ERROR_SUCCESS ==
        (e = bot_command(capacity, sizeof(capacity), true, 8))) {
      u32 last = be32(dma->data);
      disk.block_size = be32(dma->data + 4);
      disk.blocks = (u64)last + 1;
      if (0xFFFFFFFF == last) {
        LOG("disk larger than 2TiB, READ CAPACITY(16) unsupported\n");
        return false;
      }
      if (disk.block_size < 512 || disk.block_size > DATA_BUF_SIZE ||
          (disk.block_size & (disk.block_size - 1))) {
        LOG("unsupported block size %u\n", disk.block_size);
        return false;
      }
      LOG("disk: %lu blocks of %u bytes\n", (unsigned long)disk.blocks,
          disk.block_size);
      return true;
    }
    scsi_request_sense();
    msleep(100);
  }
  LOG("READ CAPACITY failed: %s (%d)\n", error_name(e), e);
  return false;
}

// Byte-addressed whole-disk access, split into commands that fit dma->data.
static bool disk_io(bool write, u64 offset, void *buf, size_t count) {
  u32 bs = disk.block_size;
  u32 max_blocks = DATA_BUF_SIZE / bs;
  u8 *p = buf;
  while (count) {
    u64 lba = offset / bs;
    u32 skip = (u32)(offset % bs);
    u64 want = (skip + count + bs - 1) / bs;
    u32 n = want > max_blocks ? max_blocks : (u32)want;
    size_t take = (size_t)n * bs - skip;
    if (take > count) {
      take = count;
    }
    if (!write) {
      if (!scsi_rw(false, lba, n)) {
        return false;
      }
      memcpy(p, dma->data + skip, take);
    } else {
      if ((skip || take < (size_t)n * bs) && !scsi_rw(false, lba, n)) {
        return false;
      }
      memcpy(dma->data + skip, p, take);
      if (!scsi_rw(true, lba, n)) {
        return false;
      }
    }
    p += take;
    offset += take;
    count -= take;
  }
  return true;
}

// --- Partitions ---

static bool add_partition(int index, u64 first_block, u64 num_blocks) {
  if (0 == num_blocks || first_block >= disk.blocks ||
      num_blocks > disk.blocks - first_block) {
    LOG("partition %d out of range, ignored\n", index);
    return false;
  }
  nodes[index].present = true;
  nodes[index].start = first_block * disk.block_size;
  nodes[index].size = num_blocks * disk.block_size;
  LOG("partition %d: block %lu, %lu blocks\n", index,
      (unsigned long)first_block, (unsigned long)num_blocks);
  return true;
}

static void read_gpt(void) {
  u8 hdr[512];
  if (!disk_io(false, disk.block_size, hdr, sizeof(hdr)) ||
      0 != memcmp(hdr, "EFI PART", 8)) {
    LOG("protective MBR without a GPT header\n");
    return;
  }
  u64 entries_lba = le64(hdr + 72);
  u32 entry_size = le32(hdr + 84);
  u32 num_entries = le32(hdr + 80);
  if (entry_size < 128 || entry_size > 512) {
    LOG("GPT entry size %u unsupported\n", entry_size);
    return;
  }
  for (u32 i = 0; i < num_entries && i < NUM_NODES - 1; i++) {
    u8 e[512];
    if (!disk_io(false, entries_lba * disk.block_size + (u64)i * entry_size,
                 e, entry_size)) {
      return;
    }
    static const u8 unused[16];
    if (0 == memcmp(e, unused, 16)) {
      continue;
    }
    u64 first = le64(e + 32), last = le64(e + 40);
    if (last >= first) {
      add_partition((int)i + 1, first, last - first + 1);
    }
  }
}

static void read_partition_table(void) {
  u8 mbr[512];
  if (!disk_io(false, 0, mbr, sizeof(mbr))) {
    return;
  }
  if (0x55 != mbr[510] || 0xAA != mbr[511]) {
    LOG("no partition table\n");
    return;
  }
  for (int i = 0; i < 4; i++) {
    u8 status = mbr[446 + 16 * i];
    if (0x00 != status && 0x80 != status) {
      LOG("boot sector without a partition table\n");
      return;
    }
  }
  for (int i = 0; i < 4; i++) {
    if (0xEE == mbr[446 + 16 * i + 4]) {
      read_gpt();
      return;
    }
  }
  for (int i = 0; i < 4; i++) {
    const u8 *e = mbr + 446 + 16 * i;
    u8 type = e[4];
    if (0 == type || 0x05 == type || 0x0F == type || 0x85 == type) {
      continue;
    }
    add_partition(i + 1, le32(e + 8), le32(e + 12));
  }
}

// --- Serving ---

static struct partition *node_for(int connection) {
  for (int i = 0; i < NUM_NODES; i++) {
    if (nodes[i].present && nodes[i].reader == connection) {
      return &nodes[i];
    }
  }
  return NULL;
}

static err_t usbd_io(bool write, int connection, void *buf, size_t count,
                     size_t offset, size_t *out_len) {
  struct partition *part = node_for(connection);
  if (!part) {
    return ERROR_NO_FILE;
  }
  if (offset >= part->size) {
    *out_len = 0;
    return ERROR_SUCCESS;
  }
  if (count > part->size - offset) {
    count = (size_t)(part->size - offset);
  }
  if (!disk_io(write, part->start + offset, buf, count)) {
    return ERROR_GENERIC_TODO;
  }
  *out_len = count;
  return ERROR_SUCCESS;
}

static err_t usbd_read(int connection, void *buf, size_t count, size_t offset,
                       size_t *out_len, u64 request_id, int reply) {
  (void)request_id;
  (void)reply;
  return usbd_io(false, connection, buf, count, offset, out_len);
}

static err_t usbd_write(int connection, const void *buf, size_t count,
                        size_t offset, size_t *out_len, u64 request_id,
                        int reply) {
  (void)request_id;
  (void)reply;
  return usbd_io(true, connection, (void *)buf, count, offset, out_len);
}

static const struct fs_server_ops usbd_ops = {
    .read = usbd_read,
    .write = usbd_write,
};

static err_t resolve_attach(const char *path, int *out_od) {
  const char *rest = NULL;
  if (-1 == mount_table_resolve(path, out_od, &rest) || (rest && *rest)) {
    return ERROR_NO_FILE;
  }
  return ERROR_SUCCESS;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: usbd <pci-path> <attach-path>\n");
    return 1;
  }
  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }
  LOG("started for %s\n", argv[1]);

  // Closing a node's reader unserved is what fails opens of an absent node.
  int attach[NUM_NODES];
  char names[NUM_NODES][64];
  for (int i = 0; i < NUM_NODES; i++) {
    if (0 == i) {
      snprintf(names[i], sizeof(names[i]), "%s", argv[2]);
    } else {
      snprintf(names[i], sizeof(names[i]), "%sp%d", argv[2], i);
    }
    if (ERROR_SUCCESS != resolve_attach(names[i], &attach[i])) {
      attach[i] = -1;
    }
  }

  if (ehci_init()) {
    enumerate_root();
    if (!disk.found) {
      LOG("no mass-storage device found\n");
    } else if (scsi_init()) {
      nodes[0].present = true;
      nodes[0].start = 0;
      nodes[0].size = disk.blocks * disk.block_size;
      read_partition_table();
    }
  }

  int channels[NUM_NODES];
  size_t num_channels = 0;
  for (int i = 0; i < NUM_NODES; i++) {
    if (!nodes[i].present || -1 == attach[i]) {
      nodes[i].present = false;
      if (-1 != attach[i]) {
        close(attach[i]);
      }
      continue;
    }
    nodes[i].reader = attach[i];
    channels[num_channels++] = attach[i];
    LOG("serving '%s'\n", names[i]);
  }

  if (0 == num_channels) {
    return 0;
  }
  fs_server_set_offsets(FS_SERVER_OFFSETS_SEEKABLE);
  fs_server_run(channels, num_channels, &usbd_ops, NULL);
  return 0;
}
