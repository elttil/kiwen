// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <mount_table.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uptime.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libgfx/gfx_screen.h"
#include "../libpci/pci_client.h"

#define LOG_BUFFER_SIZE (128 * 1024)
static char log_buffer[LOG_BUFFER_SIZE];
static size_t log_length = 0;

// Intel PRM names, Ivy Bridge Vol 3 Part 3 unless noted. Pipe A / panel
// fitter 0; add PIPE_SPACING or PF_SPACING_* for the others.
#define PIPE_SPACING 0x1000

#define PIPE_HTOTAL_A 0x60000
#define PIPE_VTOTAL_A 0x6000C
#define PIPE_SRCSZ_A 0x6001C

#define PIPE_CONF_A 0x70008
#define PIPE_FRMCNT_A 0x70040
#define PIPE_FLIPCNT_A 0x70044

#define PRI_CTL_A 0x70180
#define PRI_LINOFF_A 0x70184
#define PRI_STRIDE_A 0x70188
#define PRI_SURF_A 0x7019C
#define PRI_TILEOFF_A 0x701A4
#define PRI_SURFLIVE_A 0x701AC

#define PF_WIN_POS_0 0x68070
#define PF_WIN_SZ_0 0x68074
#define PF_CTRL_0 0x68080
#define PF_SPACING_1 0x800
#define PF_SPACING_2 0x1000

#define VGA_CONTROL 0x41000

#define DE_ISR 0x44000
#define DE_IMR 0x44004
#define DE_IIR 0x44008
#define DE_IER 0x4400C

// Not in the PRM; Linux's name (GFX_FLSH_CNTL_GEN6, gt/intel_gt_regs.h).
#define GFX_FLSH_CNTL 0x101008

// GTTADR starts this far into GTTMMADR (Vol 3 Part 2, 1.10).
#define GTTADR_OFFSET 0x200000

// PCI config space of 00:02.0 (Vol 3 Part 2).
#define GTTMMADR 0x10
#define GMADR 0x18
#define MGGC0 0x50
#define BDSM 0x5C

static struct pci_device device;

static volatile u32 *mmio;
static u32 rd(u32 off) {
  return mmio[off / 4];
}
static void wr(u32 off, u32 v) {
  mmio[off / 4] = v;
}

__attribute__((format(printf, 1, 2))) static void LOG(const char *fmt, ...) {
  char line[256];
  int n = snprintf(line, sizeof(line), "[%7lu] [i915d] ",
                   (unsigned long)uptime_ms());
  if (n < 0 || n >= (int)sizeof(line)) {
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  int m = vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
  va_end(ap);
  if (m < 0) {
    return;
  }
  size_t len = (size_t)n + (size_t)m;
  if (len >= sizeof(line)) {
    len = sizeof(line) - 1;
  }

  UNUSED(write(2, line, len));

  size_t room = LOG_BUFFER_SIZE - log_length;
  if (len > room) {
    len = room;
  }
  memcpy(log_buffer + log_length, line, len);
  log_length += len;
}

static err_t i915d_read(void *buf, size_t count, size_t offset,
                        size_t *out_len) {
  if (offset >= log_length) {
    *out_len = 0;
    return ERROR_SUCCESS;
  }
  size_t n = log_length - offset;
  if (n > count) {
    n = count;
  }
  memcpy(buf, log_buffer + offset, n);
  *out_len = n;
  return ERROR_SUCCESS;
}

u32 src_width;
u32 src_height;
u32 native_width;
u32 native_height;

static void dump(void) {
  for (u32 p = 0; p < 3; p++) {
    u32 o = p * PIPE_SPACING;
    u32 conf = rd(PIPE_CONF_A + o);
    if (!(conf & (1u << 30))) {
      continue;
    }
    u32 src = rd(PIPE_SRCSZ_A + o), ht = rd(PIPE_HTOTAL_A + o),
        vt = rd(PIPE_VTOTAL_A + o);
    LOG("pipe %c: src %ux%u, native %ux%u, frame %u\n", 'A' + p,
        (src >> 16) + 1, (src & 0xFFF) + 1, (ht & 0xFFF) + 1, (vt & 0xFFF) + 1,
        rd(PIPE_FRMCNT_A + o));
    src_width = (src >> 16) + 1;
    src_height = (src & 0xFFF) + 1;
    native_width = (ht & 0xFFF) + 1;
    native_height = (vt & 0xFFF) + 1;
    LOG("  plane cntr %08x strie %u surf %08x live %08x linoff %u\n",
        rd(PRI_CTL_A + o), rd(PRI_STRIDE_A + o), rd(PRI_SURF_A + o),
        rd(PRI_SURFLIVE_A + o), rd(PRI_LINOFF_A + o));
  }
  for (u32 f = 0; f < 3; f++) {
    u32 o = f == 2 ? PF_SPACING_2 : f * PF_SPACING_1;
    LOG("pfit %c: ctl %08x pos %08x sz %08x\n", 'A' + f, rd(PF_CTRL_0 + o),
        rd(PF_WIN_POS_0 + o), rd(PF_WIN_SZ_0 + o));
  }
  LOG("vgacntrl %08x\n", rd(VGA_CONTROL));
}

// Where the frame region lives in GPU address space: header page, then
// buffer 0, then buffer 1, all inside stolen memory.
#define FRAME_BASE 0x1000000

static struct gfx_screen screen;
u32 pitch;
u64 buffer_size;
u64 frame_size;

uintptr_t buffer_address(u32 index) {
  return FRAME_BASE + GFX_FRAME_HEADER_SIZE + index * buffer_size;
}

bool present_pending = false;
u32 present_seq;
uintptr_t present_address;

void i915d_present(u32 index, const struct gfx_damage *damage, u32 seq) {
  (void)damage;
  present_address = buffer_address(index);
  present_seq = seq;
  present_pending = true;
  wr(PRI_SURF_A, present_address);
}

void i915d_poll(void) {
  if (present_pending &&
      (rd(PRI_SURFLIVE_A) & 0xFFFFF000) == present_address) {
    present_pending = false;
    gfx_screen_presented(present_seq);
  }
}

void setup(uintptr_t address);

void verdict(int od, char c) {
  if (-1 == od) {
    return;
  }
  UNUSED(sa_ipc_send(od, &c, 1, NULL, 0, NULL, TIMEOUT_IPC_DEFAULT));
  close(od);
}

uintptr_t stolen_base;

void gtt_map_region(uintptr_t address, size_t size) {
  volatile u32 *gtt = (volatile u32 *)((u8 *)mmio + GTTADR_OFFSET);
  size_t start_page = address / 0x1000;
  size_t page_size = size / 0x1000;

  for (u32 i = 0; i < page_size; i++) {
    u64 phys = stolen_base + address + (u64)i * 4096;
    gtt[start_page + i] =
        (u32)(phys & 0xFFFFF000) | (u32)((phys >> 28) & 0xFF0) | 1;
  }
  (void)gtt[start_page + page_size - 1]; // posting read
  wr(GFX_FLSH_CNTL, 1);
  (void)rd(GFX_FLSH_CNTL);
}

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: i915d <pci-path> <serve-path> [verdict-path]\n");
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }

  int serve_reader;
  if (-1 == mount_table_resolve(argv[2], &serve_reader, NULL)) {
    LOG("'%s' not in our mount table: %s (errno %d)\n", argv[2],
        strerror(errno), errno);
    return 1;
  }
  int verdict_od = -1;
  if (argc >= 4) {
    if (-1 == mount_table_resolve(argv[3], &verdict_od, NULL)) {
      LOG("'%s' not in our mount table: %s (errno %d)\n", argv[3],
          strerror(errno), errno);
      return 1;
    }
  }

  LOG("started for %s\n", argv[1]);
  u32 id;
  if (ERROR_SUCCESS == (e = pci_read32(&device, 0x00, &id))) {
    LOG("vendor=%04x device=%04x\n", id & 0xFFFF, (id >> 16) & 0xFFFF);
  } else {
    LOG("config read failed: %s (%d)\n", error_name(e), e);
  }

  if (ERROR_SUCCESS !=
      (e = pci_command_set(&device, PCI_COMMAND_MEMORY_SPACE, 0))) {
    LOG("memory-space enable failed: %s (%d)\n", error_name(e), e);
    verdict(verdict_od, 'N');
    return 1;
  }

  if (ERROR_SUCCESS != (e = pci_map_bar(&device, 0, (void **)&mmio))) {
    LOG("Mapping MMIO failed: %s (%d)\n", error_name(e), e);
    verdict(verdict_od, 'N');
    return 1;
  }

  dump();

  u32 gttmmadr;
  if (ERROR_SUCCESS == (e = pci_read32(&device, GTTMMADR, &gttmmadr))) {
    LOG("GTTMMADR: %x\n", gttmmadr);
  } else {
    LOG("GTTMMADR read failed: %s (%d)\n", error_name(e), e);
  }
  u32 gmadr;
  if (ERROR_SUCCESS == (e = pci_read32(&device, GMADR, &gmadr))) {
    LOG("GMADR: %x\n", gmadr);
  } else {
    LOG("GMADR read failed: %s (%d)\n", error_name(e), e);
  }

  u32 bdsm, ggc;
  if (ERROR_SUCCESS != (e = pci_read32(&device, BDSM, &bdsm)) ||
      ERROR_SUCCESS != (e = pci_read32(&device, MGGC0, &ggc))) {
    LOG("config read failed: %s (%d)\n", error_name(e), e);
    verdict(verdict_od, 'N');
    return 1;
  }
  stolen_base = bdsm & 0xFFF00000;
  u64 stolen_size = (u64)((ggc >> 3) & 0x1F) * 32 * 1024 * 1024;
  LOG("stolen_base: %lx, %lu MB\n", (unsigned long)stolen_base,
      (unsigned long)(stolen_size >> 20));

  // Probe: nothing below this touches the display until the verdict is 'T'.
  native_width = (rd(PIPE_HTOTAL_A) & 0xFFF) + 1;
  native_height = (rd(PIPE_VTOTAL_A) & 0xFFF) + 1;
  pitch = (native_width * 4 + 63) & ~63u;
  buffer_size = gfx_buffer_stride(pitch, native_height);
  frame_size = gfx_frame_bytes_pitched(pitch, native_height);
  if (!(rd(PIPE_CONF_A) & (1u << 30)) ||
      FRAME_BASE + frame_size > stolen_size) {
    LOG("pipe A off or stolen memory too small, leaving the display\n");
    verdict(verdict_od, 'N');
    return 0;
  }
  verdict(verdict_od, 'T');

  gtt_map_region(FRAME_BASE, frame_size);
  if (ERROR_SUCCESS !=
          (e = pci_map_bar_range(&device, 2, FRAME_BASE, frame_size,
                                 (void **)&screen.frame)) ||
      ERROR_SUCCESS != (e = pci_bar_subrange(&device, 2, FRAME_BASE, frame_size,
                                             &screen.frame_od))) {
    LOG("Mapping the frame region failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  memset(screen.frame, 0, frame_size);
  screen.frame->magic = GFX_FRAME_MAGIC;
  screen.frame->version = GFX_FRAME_VERSION;
  screen.frame->width = native_width;
  screen.frame->height = native_height;
  screen.frame->pitch = pitch;
  screen.frame->flags = GFX_FRAME_PRESENT;
  screen.present = i915d_present;
  screen.read = i915d_read;

  setup(buffer_address(0));
  LOG("scanning out %ux%u, pitch %u\n", native_width, native_height, pitch);

  LOG("serving '%s'\n", argv[2]);

  gfx_screen_run(serve_reader, &screen, i915d_poll);
}

void setup(uintptr_t address) {
  u32 cntr = rd(PRI_CTL_A);
  cntr = (cntr & ~(0xFu << 26) & ~(1u << 10)) | (6u << 26) | (1u << 14);
  wr(PRI_CTL_A, cntr); // BGRX8888, linear, trickle feed off
  wr(PRI_STRIDE_A, pitch);
  wr(PRI_LINOFF_A, 0);
  wr(PRI_TILEOFF_A, 0);

  // Wait for vblank
  u32 old = rd(PIPE_FRMCNT_A);
  for (; old == rd(PIPE_FRMCNT_A);) {
    msleep(1);
  }
  // quickly set it up
  wr(PIPE_SRCSZ_A, ((native_width - 1) << 16) | (native_height - 1));
  wr(PRI_STRIDE_A, pitch);
  wr(PRI_SURF_A, address); // arms the plane

  int pf = 0; // A
  wr(PF_CTRL_0 + pf, 0);
  wr(PF_WIN_POS_0 + pf, 0);
  wr(PF_WIN_SZ_0 + pf, 0); // arms the fitter
}
