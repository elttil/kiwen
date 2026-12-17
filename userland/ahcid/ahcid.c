// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
// AHCI driver: one controller, first SATA port found. Reads are NCQ; an NCQ
// command is done when the device clears its PxSACT bit (SATA 3.2 13.6.4.1),
// not PxCI, which clears on acceptance. SATA allows one non-NCQ command at a
// time, so writes are synchronous on AHCID_SYNC_SLOT.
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

#define LOG(fmt, ...) logmsg("ahcid", fmt, ##__VA_ARGS__)

#define AHCID_DIAG_LOGGING 0

#define SECTOR_SIZE 512
// Sectors per staging buffer. Each buffer is one contiguous run, so one
// PRDT entry describes it; an entry holds at most 4MiB (AHCI 4.2.3.3).
// A sync buffer must cover FS_DATA_MAX plus 511 bytes of misalignment.
#define READ_SLOT_SECTORS 512
#define SYNC_SECTORS 96
_Static_assert(READ_SLOT_SECTORS * 512 <= (4u << 20) &&
                   SYNC_SECTORS * 512 <= (4u << 20),
               "a staging buffer fits one PRDT entry");

#define ATA_DEV_BUSY 0x80
#define ATA_DEV_DRQ 0x08

#define HBA_PxIS_SDBS (1 << 3) // Set Device Bits FIS - real NCQ completion
#define HBA_PxIS_TFES (1 << 30)

#define ATA_CMD_READ_DMA_EX 0x25
#define ATA_CMD_WRITE_DMA_EX 0x35
#define ATA_CMD_READ_FPDMA_QUEUED 0x60

typedef enum {
  FIS_TYPE_REG_H2D = 0x27,
} FIS_TYPE;

struct HBA_PRDT_ENTRY {
  u32 dba;
  u32 dbau;
  u32 rsv0;
  u32 dbc : 22;
  u32 rsv1 : 9;
  u32 i : 1;
};

// A read of READ_SLOT_SECTORS straight into memory whose every page lies
// somewhere else needs an entry per page.
#define AHCID_PRDT_MAX (READ_SLOT_SECTORS * SECTOR_SIZE / 4096)

struct HBA_CMD_TBL {
  u8 cfis[64];
  u8 acmd[16];
  u8 rsv[48];
  struct HBA_PRDT_ENTRY prdt_entry[AHCID_PRDT_MAX];
};
// What one command's table takes of cmdtbl_buf: a multiple of 128 (AHCI
// 4.2.2).
#define AHCID_CMD_TABLE_BYTES 2048
_Static_assert(sizeof(struct HBA_CMD_TBL) <= AHCID_CMD_TABLE_BYTES,
               "a command table fits its place");

struct FIS_REG_H2D {
  u8 fis_type;
  u8 pmport : 4;
  u8 rsv0 : 3;
  u8 c : 1;
  u8 command;
  u8 featurel;
  u8 lba0;
  u8 lba1;
  u8 lba2;
  u8 device;
  u8 lba3;
  u8 lba4;
  u8 lba5;
  u8 featureh;
  u8 countl;
  u8 counth;
  u8 icc;
  u8 control;
  u8 rsv1[4];
};

// The Register H2D FIS with NCQ's field meanings, laid out as QEMU's NCQFrame.
struct FIS_NCQ_H2D {
  u8 fis_type;
  u8 pmport : 4;
  u8 rsv0 : 3;
  u8 c : 1;
  u8 command;
  u8 sector_count_low; // FIS_REG_H2D's featurel
  u8 lba0;
  u8 lba1;
  u8 lba2;
  u8 fua; // FIS_REG_H2D's device; bit 7 = Force Unit Access
  u8 lba3;
  u8 lba4;
  u8 lba5;
  u8 sector_count_high; // FIS_REG_H2D's featureh
  u8 tag;               // bits 7:3 = NCQ tag, bit 0 = RARC (unused)
  u8 prio;
  u8 icc;
  u8 control;
  u8 aux[4];
};

struct HBA_PORT {
  u32 clb;
  u32 clbu;
  u32 fb;
  u32 fbu;
  u32 is;
  u32 ie;
  u32 cmd;
  u32 rsv0;
  u32 tfd;
  u32 sig;
  u32 ssts;
  u32 sctl;
  u32 serr;
  u32 sact;
  u32 ci;
  u32 sntf;
  u32 fbs;
  u32 rsv1[11];
  u32 vendor[4];
};

struct HBA_MEM {
  u32 cap;
  u32 ghc;
  u32 is;
  u32 pi;
  u32 vs;
  u32 ccc_ctl;
  u32 ccc_pts;
  u32 em_loc;
  u32 em_ctl;
  u32 cap2;
  u32 bohc;
  u8 rsv[0xA0 - 0x2C];
  u8 vendor[0x100 - 0xA0];
  struct HBA_PORT ports[1];
};

struct HBA_CMD_HEADER {
  u8 cfl : 5;
  u8 a : 1;
  u8 w : 1;
  u8 p : 1;
  u8 r : 1;
  u8 b : 1;
  u8 c : 1;
  u8 rsv0 : 1;
  u8 pmp : 4;
  u16 prdtl;
  volatile u32 prdbc;
  u32 ctba;
  u32 ctbau;
  u32 rsv1[4];
};

#define SATA_SIG_ATA 0x00000101
#define SATA_SIG_ATAPI 0xEB140101
#define SATA_SIG_SEMB 0xC33C0101
#define SATA_SIG_PM 0x96690101

#define AHCI_DEV_NULL 0
#define AHCI_DEV_SATA 1
#define AHCI_DEV_SEMB 2
#define AHCI_DEV_PM 3
#define AHCI_DEV_SATAPI 4

#define HBA_PORT_IPM_ACTIVE 1
#define HBA_PORT_DET_PRESENT 3

#define AHCI_GHC_IE (1 << 1)     // AHCI 3.1.2
#define AHCI_CAP_S64A (1u << 31) // AHCI 3.1.1: 64-bit addresses
// PxIE, AHCI 3.3.2. PxIE.TFEE has HBA_PxIS_TFES's bit position.
#define AHCI_PxIE_DHRE (1 << 0)
#define AHCI_PxIE_SDBE (1 << 3)

static volatile struct HBA_MEM *hba;
static volatile struct HBA_PORT *active_port;
static struct pci_device device;

static struct pci_dma clb_buf, fb_buf, cmdtbl_buf;

// At most 31: AHCID_SYNC_SLOT takes the next command slot.
#define AHCID_NCQ_SLOTS 8
#define AHCID_SYNC_SLOT AHCID_NCQ_SLOTS
static struct pci_dma ncq_buf[AHCID_NCQ_SLOTS];
static struct pci_dma sync_buf;

// Indexed by NCQ tag.
struct ncq_slot {
  bool in_use;
  // The disk wrote the client's buffer itself: nothing to copy.
  bool direct;
  struct fs_server_request *request;
  size_t sector_offset;
  size_t byte_count;
  u32 lba;          // kept only for error-path logging
  u32 sector_count; // kept only for error-path logging
  u64 issued_at_ms;
  bool overdue_logged;
};
static struct ncq_slot ncq_slots[AHCID_NCQ_SLOTS];

struct pending_read {
  struct fs_server_request *request;
  u32 lba;
  u32 sector_count;
  size_t sector_offset;
  size_t byte_count;
};
#define AHCID_READ_QUEUE_MAX 16
static struct pending_read read_queue[AHCID_READ_QUEUE_MAX];
static size_t read_queue_count = 0;

static u32 check_type(volatile struct HBA_PORT *port) {
  u32 ssts = port->ssts;
  u8 ipm = (ssts >> 8) & 0x0F;
  u8 det = ssts & 0x0F;

  if (det != HBA_PORT_DET_PRESENT) {
    return AHCI_DEV_NULL;
  }
  if (ipm != HBA_PORT_IPM_ACTIVE) {
    return AHCI_DEV_NULL;
  }

  switch (port->sig) {
  case SATA_SIG_ATAPI:
    return AHCI_DEV_SATAPI;
  case SATA_SIG_SEMB:
    return AHCI_DEV_SEMB;
  case SATA_SIG_PM:
    return AHCI_DEV_PM;
  default:
    return AHCI_DEV_SATA;
  }
}

static void ahci_stop_command_execution(volatile struct HBA_PORT *port) {
  port->cmd &= ~((u32)1 << 0);
  port->cmd &= ~((u32)1 << 4);
  for (; (port->cmd & (1 << 14)) || (port->cmd & (1 << 15));)
    ;
}

static void ahci_start_command_execution(volatile struct HBA_PORT *port) {
  for (; port->cmd & (1 << 14);)
    ;
  // FRE (PxCMD bit 4): without it no D2H FIS lands and no completion
  // interrupt is raised, though the data transfer still works.
  port->cmd |= ((u32)1 << 4);
  port->cmd |= ((u32)1 << 0);
}

static void ahci_set_base(volatile struct HBA_PORT *port) {
  u32 clb_address = (u32)clb_buf.device_addr;
  u32 fb_address = (u32)fb_buf.device_addr;
  u32 command_table_array = (u32)cmdtbl_buf.device_addr;

  ahci_stop_command_execution(port);

  port->clb = clb_address & (~(u32)(0x3FF));
  port->clbu = 0;
  port->fb = fb_address;
  port->fbu = 0;

  struct HBA_CMD_HEADER *cmdheader = (struct HBA_CMD_HEADER *)clb_buf.virt;
  for (u8 i = 0; i < 32; i++) {
    cmdheader[i].prdtl = 1;
    cmdheader[i].ctba = command_table_array + i * AHCID_CMD_TABLE_BYTES;
    cmdheader[i].ctbau = 0;
  }

  ahci_start_command_execution(port);
}

static struct HBA_CMD_TBL *ahci_fill_slot_prdt(u8 slot, u32 count,
                                               u64 phys_buffer, u8 is_write,
                                               u8 cfl_dwords) {
  struct HBA_CMD_HEADER *cmdheader = (struct HBA_CMD_HEADER *)clb_buf.virt;
  cmdheader += slot;
  cmdheader->w = is_write;
  cmdheader->cfl = cfl_dwords;
  cmdheader->prdtl = 1;

  size_t ctba_offset = cmdheader->ctba - (u32)cmdtbl_buf.device_addr;
  struct HBA_CMD_TBL *cmdtbl =
      (struct HBA_CMD_TBL *)((u8 *)cmdtbl_buf.virt + ctba_offset);

  memset((void *)cmdtbl, 0, offsetof(struct HBA_CMD_TBL, prdt_entry[1]));
  cmdtbl->prdt_entry[0].dba = (u32)phys_buffer;
  cmdtbl->prdt_entry[0].dbc = count * SECTOR_SIZE - 1;
  cmdtbl->prdt_entry[0].i = 1;
  return cmdtbl;
}

static bool ahci_fill_and_issue_sync(u32 startl, u32 starth, u32 count,
                                     u64 phys_buffer, u8 is_write) {
  if (count > SYNC_SECTORS) {
    LOG("command spans more sectors than one staging buffer holds\n");
    return false;
  }
  active_port->is = (u32)-1;

  struct HBA_CMD_TBL *cmdtbl =
      ahci_fill_slot_prdt(AHCID_SYNC_SLOT, count, phys_buffer, is_write,
                          sizeof(struct FIS_REG_H2D) / sizeof(u32));

  struct FIS_REG_H2D *cmdfis = (struct FIS_REG_H2D *)(&cmdtbl->cfis);
  cmdfis->fis_type = FIS_TYPE_REG_H2D;
  cmdfis->c = 1;
  cmdfis->command = is_write ? ATA_CMD_WRITE_DMA_EX : ATA_CMD_READ_DMA_EX;
  cmdfis->lba0 = (u8)startl;
  cmdfis->lba1 = (u8)(startl >> 8);
  cmdfis->lba2 = (u8)(startl >> 16);
  cmdfis->device = 1 << 6;
  cmdfis->lba3 = (u8)(startl >> 24);
  cmdfis->lba4 = (u8)starth;
  cmdfis->lba5 = (u8)(starth >> 8);
  cmdfis->countl = count & 0xFF;
  cmdfis->counth = (count >> 8) & 0xFF;

  u32 spin = 0;
  while ((active_port->tfd & (ATA_DEV_BUSY | ATA_DEV_DRQ)) && spin < 1000000) {
    spin++;
  }
  if (spin == 1000000) {
    LOG("AHCI port is hung\n");
    return false;
  }

  // Never |=: PxCI ORs writes in, so writing back a stale snapshot can
  // resurrect a bit the device just cleared.
  active_port->ci = (1u << AHCID_SYNC_SLOT);
  return true;
}

static bool ahci_perform_command(u32 startl, u32 starth, u32 count,
                                 u64 phys_buffer, u8 is_write) {
  if (!ahci_fill_and_issue_sync(startl, starth, count, phys_buffer, is_write)) {
    return false;
  }

  for (;;) {
    if ((active_port->ci & (1u << AHCID_SYNC_SLOT)) == 0) {
      break;
    }
    if (active_port->is & HBA_PxIS_TFES) {
      LOG("AHCI command failed\n");
      return false;
    }
  }
  if (active_port->is & HBA_PxIS_TFES) {
    LOG("AHCI command failed\n");
    return false;
  }
  return true;
}

static bool ahci_raw_read(u32 startl, u32 starth, u32 count, u64 phys_buffer) {
  return ahci_perform_command(startl, starth, count, phys_buffer, 0);
}

static bool ahci_raw_write(u32 startl, u32 starth, u32 count, u64 phys_buffer) {
  return ahci_perform_command(startl, starth, count, phys_buffer, 1);
}

// A client's buffer the disk reaches itself: addresses[i] is where it
// reaches page i.
struct direct_buffer {
  int map;
  u64 pages;
  u64 addresses[];
};

// PCI_DMA_LIMIT_64BIT if the controller takes 64-bit addresses (CAP.S64A).
static u64 direct_limit = PCI_DMA_LIMIT_32BIT;

static void *ahcid_buffer_attached(int shm, size_t length) {
  u64 pages = ((u64)length + 4095) / 4096;
  struct direct_buffer *b =
      malloc(sizeof(*b) + pages * sizeof(b->addresses[0]));
  if (!b) {
    return NULL;
  }
  // A buffer the disk cannot reach is read into through the slot.
  if (ERROR_SUCCESS != sa_pci_dma_map(device.od, shm, 0, length, direct_limit,
                                      &b->map, b->addresses, pages)) {
    free(b);
    return NULL;
  }
  b->pages = pages;
  return b;
}

static void ahcid_buffer_detached(void *ctx) {
  struct direct_buffer *b = ctx;
  UNUSED(sa_close(b->map));
  free(b);
}

// Adds [offset, offset + length) of the client's buffer to `prdt`, an entry
// per run of pages the disk reaches one after another. False if an entry
// cannot say it: an odd address or byte count (AHCI 4.2.3.3), or no entry
// left.
static bool prdt_add(const struct direct_buffer *b, u64 offset, u64 length,
                     struct HBA_PRDT_ENTRY *prdt, u32 *n) {
  if (0 != offset % 2 || 0 != length % 2) {
    return false;
  }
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
    if (AHCID_PRDT_MAX == *n) {
      return false;
    }
    prdt[*n] = (struct HBA_PRDT_ENTRY){
        .dba = (u32)address,
        .dbau = (u32)(address >> 32),
        .dbc = (u32)(run - 1),
    };
    (*n)++;
    offset += run;
    length -= run;
  }
  return true;
}

// The PRDT of a read of `count` bytes the disk makes straight into the
// request's buffer. 0 entries: it cannot, and the read goes through the
// slot.
static u32 prdt_direct(const struct fs_server_request *r, size_t count,
                       struct HBA_PRDT_ENTRY *prdt) {
  const struct direct_buffer *b = r->buffer_ctx;
  u32 n = 0;
  if (!b) {
    return 0;
  }
  if (!r->ranges) {
    if (!prdt_add(b, r->buffer_offset, count, prdt, &n)) {
      return 0;
    }
    return n;
  }
  for (size_t i = 0; i < r->range_count && count > 0; i++) {
    u64 length = r->ranges[i].length;
    if (length > count) {
      length = count;
    }
    if (!prdt_add(b, r->ranges[i].buffer_offset, length, prdt, &n)) {
      return 0;
    }
    count -= length;
  }
  return n;
}

// No BSY/DRQ wait, unlike the sync path: the HBA defers a queued command
// while the device is busy rather than rejecting it. *out_direct: the disk
// writes the request's own buffer, not ncq_buf[tag].
static bool ahci_issue_ncq_read(u8 tag, const struct pending_read *read,
                                bool *out_direct) {
  u32 lba = read->lba;
  u32 sector_count = read->sector_count;
  if (sector_count > READ_SLOT_SECTORS) {
    return false;
  }

  struct HBA_CMD_TBL *cmdtbl =
      ahci_fill_slot_prdt(tag, sector_count, ncq_buf[tag].device_addr, 0,
                          sizeof(struct FIS_NCQ_H2D) / sizeof(u32));
  // Whole sectors only: the disk transfers nothing less.
  *out_direct = false;
  if (0 == read->sector_offset &&
      (size_t)sector_count * SECTOR_SIZE == read->byte_count) {
    struct HBA_PRDT_ENTRY prdt[AHCID_PRDT_MAX];
    u32 n = prdt_direct(read->request, read->byte_count, prdt);
    if (n > 0) {
      struct HBA_CMD_HEADER *cmdheader =
          (struct HBA_CMD_HEADER *)clb_buf.virt + tag;
      prdt[n - 1].i = 1;
      memcpy(cmdtbl->prdt_entry, prdt, n * sizeof(prdt[0]));
      cmdheader->prdtl = (u16)n;
      *out_direct = true;
    }
  }

  struct FIS_NCQ_H2D *cmdfis = (struct FIS_NCQ_H2D *)(&cmdtbl->cfis);
  cmdfis->fis_type = FIS_TYPE_REG_H2D;
  cmdfis->c = 1;
  cmdfis->command = ATA_CMD_READ_FPDMA_QUEUED;
  cmdfis->sector_count_low = sector_count & 0xFF;
  cmdfis->sector_count_high = (sector_count >> 8) & 0xFF;
  cmdfis->lba0 = (u8)lba;
  cmdfis->lba1 = (u8)(lba >> 8);
  cmdfis->lba2 = (u8)(lba >> 16);
  cmdfis->fua = 0;
  cmdfis->lba3 = (u8)(lba >> 24);
  cmdfis->lba4 = 0;
  cmdfis->lba5 = 0;
  cmdfis->tag = (u8)(tag << 3);
  cmdfis->prio = 0;
  cmdfis->icc = 0;
  cmdfis->control = 0;

  // PxSACT before PxCI (AHCI 5.5.1). Never |=: both OR writes in, so writing
  // back a stale snapshot re-activates a tag that already completed.
  active_port->sact = (1u << tag);
  active_port->ci = (1u << tag);
  return true;
}

static err_t ahci_sync_read(size_t offset, void *buf, size_t count,
                            size_t *out_len) {
  if (!active_port) {
    return ERROR_NO_FILE;
  }

  u32 lba = (u32)(offset / SECTOR_SIZE);
  size_t sector_offset = offset % SECTOR_SIZE;
  u32 sector_count =
      (u32)((sector_offset + count + SECTOR_SIZE - 1) / SECTOR_SIZE);
  if (0 == sector_count) {
    sector_count = 1;
  }
  if (sector_count > SYNC_SECTORS) {
    return ERROR_INVALID_ARGUMENT;
  }

  if (!ahci_raw_read(lba, 0, sector_count, sync_buf.device_addr)) {
    return ERROR_GENERIC_TODO;
  }
  memcpy(buf, (u8 *)sync_buf.virt + sector_offset, count);
  *out_len = count;
  return ERROR_SUCCESS;
}

static void ahcid_pump_read_queue(void) {
  while (read_queue_count > 0) {
    u8 tag;
    bool found = false;
    for (tag = 0; tag < AHCID_NCQ_SLOTS; tag++) {
      if (!ncq_slots[tag].in_use) {
        found = true;
        break;
      }
    }
    if (!found) {
      return;
    }

    struct pending_read next = read_queue[0];
    memmove(&read_queue[0], &read_queue[1],
            (--read_queue_count) * sizeof(read_queue[0]));

    bool direct;
    if (!ahci_issue_ncq_read(tag, &next, &direct)) {
      LOG("ahci_issue_ncq_read failed for reply_od=%d\n",
          next.request->reply_od);
      fs_server_complete(next.request, ERROR_GENERIC_TODO);
      continue;
    }
    ncq_slots[tag] = (struct ncq_slot){
        .in_use = true,
        .direct = direct,
        .request = next.request,
        .sector_offset = next.sector_offset,
        .byte_count = next.byte_count,
        .lba = next.lba,
        .sector_count = next.sector_count,
        .issued_at_ms = uptime_ms(),
    };
  }
}

// The first `count` bytes at `src`, into the request's ranges in order:
// for a buffer the disk cannot be pointed at.
static void copy_to_ranges(const struct fs_server_request *r, const u8 *src,
                           size_t count) {
  for (size_t i = 0; i < r->range_count && count > 0; i++) {
    size_t n = r->ranges[i].length;
    if (n > count) {
      n = count;
    }
    memcpy((u8 *)r->buf + r->ranges[i].buffer_offset, src, n);
    src += n;
    count -= n;
  }
}

// PxSACT, not the interrupt, says a tag is done: QEMU can raise SDBS before
// the data is ready.
static u32 ahcid_complete_done_tags(const char *via) {
  u32 sact = active_port->sact;
  u32 completed = 0;
  for (u8 tag = 0; tag < AHCID_NCQ_SLOTS; tag++) {
    if (!ncq_slots[tag].in_use || (sact & (1u << tag))) {
      continue;
    }
    struct ncq_slot done = ncq_slots[tag];
    ncq_slots[tag].in_use = false;
    u8 *src = (u8 *)ncq_buf[tag].virt + done.sector_offset;
#if AHCID_DIAG_LOGGING
    LOG("DIAG ahcid completion tag=%u reply_od=%d via=%s\n", tag,
        done.request->reply_od, via);
#endif
    // Unless the disk has already put the bytes where they go, an attached
    // buffer gets them, in one piece or over its ranges; a plain read is
    // answered from the slot, which stays untouched until the completion
    // returns.
    if (!done.direct) {
      if (done.request->ranges) {
        copy_to_ranges(done.request, src, done.byte_count);
      } else if (done.request->buf) {
        memcpy(done.request->buf, src, done.byte_count);
      } else {
        done.request->buf = src;
      }
    }
    done.request->length = done.byte_count;
    fs_server_complete(done.request, ERROR_SUCCESS);
    completed++;
  }
  return completed;
}

static void ahcid_on_irq(int od);

static void ahcid_on_irq(int od) {
  (void)od;
  // Re-arm before acking, or an interrupt arriving mid-handler is lost.
  pci_irq_arm(&device, ahcid_on_irq);

  u32 is = active_port->is;
  active_port->is = (u32)-1; // write-1-to-clear
  (void)pci_irq_ack(&device);

  if (is & HBA_PxIS_TFES) {
    // Without READ LOG EXT the failing tag is unknown, and an errored
    // command's PxSACT bit never clears, so every outstanding tag fails.
    for (u8 tag = 0; tag < AHCID_NCQ_SLOTS; tag++) {
      if (!ncq_slots[tag].in_use) {
        continue;
      }
      struct ncq_slot done = ncq_slots[tag];
      ncq_slots[tag].in_use = false;
      LOG("AHCI NCQ read failed (reply_od=%d) is=%x tfd=%x serr=%x "
          "lba=%u sector_count=%u\n",
          done.request->reply_od, is, active_port->tfd, active_port->serr,
          done.lba, done.sector_count);
      fs_server_complete(done.request, ERROR_GENERIC_TODO);
    }
    // A stale PxSACT bit would make its tag look outstanding forever.
    active_port->sact = 0;
  } else if (is & HBA_PxIS_SDBS) {
    ahcid_complete_done_tags("irq");
  }

  ahcid_pump_read_queue();
}

// Only gates the overdue log line; ahcid_poll() checks PxSACT every tick.
#define AHCID_NCQ_TIMEOUT_MS 25

static void ahcid_poll(void) {
  bool any_outstanding = false;
  for (u8 tag = 0; tag < AHCID_NCQ_SLOTS; tag++) {
    if (ncq_slots[tag].in_use) {
      any_outstanding = true;
      break;
    }
  }
  if (!any_outstanding) {
    return;
  }

  if (ahcid_complete_done_tags("poll") > 0) {
    ahcid_pump_read_queue();
    return;
  }

  u64 now = uptime_ms();
  for (u8 tag = 0; tag < AHCID_NCQ_SLOTS; tag++) {
    if (!ncq_slots[tag].in_use || ncq_slots[tag].overdue_logged) {
      continue;
    }
    if (now - ncq_slots[tag].issued_at_ms < AHCID_NCQ_TIMEOUT_MS) {
      continue;
    }
    ncq_slots[tag].overdue_logged = true;
    LOG("NCQ tag=%u reply_od=%d outstanding %lums, hardware still busy\n", tag,
        ncq_slots[tag].request->reply_od,
        (unsigned long)(now - ncq_slots[tag].issued_at_ms));
  }
}

// Watch before unmask, or the first interrupt has no listener.
static void ahcid_arm_irq(void) {
  pci_irq_arm(&device, ahcid_on_irq);
  hba->ghc |= AHCI_GHC_IE;
  active_port->ie = AHCI_PxIE_DHRE | AHCI_PxIE_SDBE | HBA_PxIS_TFES;
}

// Answered from ncq_buf[tag] once the command completes. Also a read into
// several ranges: where the bytes go is settled at the completion.
static err_t ahcid_read(struct fs_server_request *r) {
  size_t count = r->count;
  size_t offset = r->offset;
  if (!active_port) {
    return ERROR_NO_FILE;
  }

  int busy = 0;
  for (int i = 0; i < AHCID_NCQ_SLOTS; i++) {
    if (ncq_slots[i].in_use) {
      busy++;
    }
  }
#if AHCID_DIAG_LOGGING
  LOG("DIAG ahcid_read reply_od=%d read_queue_count=%d busy_slots=%d\n",
      r->reply_od, read_queue_count, busy);
#endif

  u32 lba = (u32)(offset / SECTOR_SIZE);
  size_t sector_offset = offset % SECTOR_SIZE;
  u32 sector_count =
      (u32)((sector_offset + count + SECTOR_SIZE - 1) / SECTOR_SIZE);
  if (0 == sector_count) {
    sector_count = 1;
  }
  if (sector_count > READ_SLOT_SECTORS) {
    sector_count = READ_SLOT_SECTORS;
    count = READ_SLOT_SECTORS * SECTOR_SIZE - sector_offset;
  }
  if (read_queue_count >= AHCID_READ_QUEUE_MAX) {
    LOG("read queue full, rejecting reply_od=%d\n", r->reply_od);
    return ERROR_GENERIC_TODO;
  }
  read_queue[read_queue_count++] = (struct pending_read){
      .request = r,
      .lba = lba,
      .sector_count = sector_count,
      .sector_offset = sector_offset,
      .byte_count = count,
  };
  ahcid_pump_read_queue();
  return ERROR_COMPLETES_LATER;
}

static err_t ahcid_write(struct fs_server_request *r) {
  size_t count = r->count;
  size_t offset = r->offset;
  if (!active_port) {
    return ERROR_NO_FILE;
  }

  u32 lba = (u32)(offset / SECTOR_SIZE);
  size_t sector_offset = offset % SECTOR_SIZE;
  u32 sector_count =
      (u32)((sector_offset + count + SECTOR_SIZE - 1) / SECTOR_SIZE);
  if (0 == sector_count) {
    sector_count = 1;
  }
  if (sector_count > SYNC_SECTORS) {
    sector_count = SYNC_SECTORS;
    count = SYNC_SECTORS * SECTOR_SIZE - sector_offset;
  }

  // Read-modify-write, so a partial-sector write keeps the rest of the sector.
  if (!ahci_raw_read(lba, 0, sector_count, sync_buf.device_addr)) {
    return ERROR_GENERIC_TODO;
  }
  memcpy((u8 *)sync_buf.virt + sector_offset, r->buf, count);
  if (!ahci_raw_write(lba, 0, sector_count, sync_buf.device_addr)) {
    return ERROR_GENERIC_TODO;
  }
  r->length = count;
  return ERROR_SUCCESS;
}

static bool ahci_find_and_setup_port(void) {
  for (u8 i = 0; i < 32; i++) {
    if (!((hba->pi >> i) & 1)) {
      continue;
    }
    u32 type = check_type(&hba->ports[i]);
    if (AHCI_DEV_SATA != type) {
      if (AHCI_DEV_NULL != type) {
        LOG("non-SATA device at port %d (type=%u), skipping\n", i, type);
      }
      continue;
    }

    // CAP.NCS is zero-based.
    u8 real_slots = (u8)(((hba->cap >> 8) & 0x1F) + 1);
    if (real_slots < AHCID_NCQ_SLOTS + 1) {
      LOG("controller reports only %u command slots, need %u\n", real_slots,
          AHCID_NCQ_SLOTS + 1);
      return false;
    }

    LOG("SATA drive found at port %d\n", i);
    active_port = &hba->ports[i];
    if (hba->cap & AHCI_CAP_S64A) {
      direct_limit = PCI_DMA_LIMIT_64BIT;
    }
    // A second gate independent of GHC.IE; ahcid_arm_irq() opens both.
    active_port->ie = 0;

    err_t e = ERROR_SUCCESS;
    bool ok =
        ERROR_SUCCESS ==
            (e = pci_dma_alloc(&device, 1024, PCI_DMA_LIMIT_32BIT, &clb_buf)) &&
        ERROR_SUCCESS ==
            (e = pci_dma_alloc(&device, 256, PCI_DMA_LIMIT_32BIT, &fb_buf)) &&
        ERROR_SUCCESS ==
            (e = pci_dma_alloc(&device, AHCID_CMD_TABLE_BYTES * 32,
                               PCI_DMA_LIMIT_32BIT, &cmdtbl_buf)) &&
        ERROR_SUCCESS == (e = pci_dma_alloc(&device, SECTOR_SIZE * SYNC_SECTORS,
                                            PCI_DMA_LIMIT_32BIT, &sync_buf));
    for (int tag = 0; ok && tag < AHCID_NCQ_SLOTS; tag++) {
      ok = ERROR_SUCCESS ==
           (e = pci_dma_alloc(&device, SECTOR_SIZE * READ_SLOT_SECTORS,
                              PCI_DMA_LIMIT_32BIT, &ncq_buf[tag]));
    }
    if (!ok) {
      LOG("dma buffer allocation failed: %s (%d)\n", error_name(e), e);
      return false;
    }

    ahci_set_base(active_port);
    return true;
  }
  LOG("no SATA port found\n");
  return false;
}

static const struct fs_server_ops ahcid_ops = {
    .open = NULL,
    .read = ahcid_read,
    // One command for the whole range, as a read into one piece is.
    .read_bufv = ahcid_read,
    .buffer_attached = ahcid_buffer_attached,
    .buffer_detached = ahcid_buffer_detached,
    .write = ahcid_write,
    .close = NULL,
};

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: ahcid <pci-path> <serve-path>\n");
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }
  LOG("started for %s\n", argv[1]);

  if (ERROR_SUCCESS != (e = pci_map_bar(&device, 5, (void **)&hba))) {
    LOG("failed to map ABAR: %s (%d)\n", error_name(e), e);
    return 1;
  }
  // Subscribing installs the kernel-side handler, so it precedes any unmask.
  if (ERROR_SUCCESS != (e = pci_open_interrupt(&device, NULL))) {
    LOG("failed to subscribe to interrupt: %s (%d)\n", error_name(e), e);
    return 1;
  }

  // The line may be shared, so it stays masked until ahcid_arm_irq().
  hba->ghc &= ~AHCI_GHC_IE;

  if (!ahci_find_and_setup_port()) {
    return 1;
  }
  LOG("AHCI initialized\n");

  int serve_reader;
  if (-1 == mount_table_resolve(argv[2], &serve_reader, NULL)) {
    LOG("'%s' not in our mount table: %s (errno %d)\n", argv[2],
        strerror(errno), errno);
    return 1;
  }
  LOG("serving '%s'\n", argv[2]);

  ahcid_arm_irq();

  int server_channels[] = {serve_reader};
  fs_server_set_offsets(FS_SERVER_OFFSETS_SEEKABLE);
  fs_server_set_transfer_max(READ_SLOT_SECTORS * SECTOR_SIZE);
  fs_server_set_own_output(FS_OP_READ);
  fs_server_run(server_channels, 1, &ahcid_ops, ahcid_poll);
}
