// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <typedefs.h>

#include "../libgfx/gfx_screen.h"
#include "../libpci/pci_client.h"
#include "virtio_gpu.h"

#define LOG(fmt, ...) logmsg("virtio_gpud", fmt, ##__VA_ARGS__)

// A virtio-gpu scanout as a gfxproto display host (see gfx_screen.h). The
// client's front buffer is copied into the gpu_screen's backing, which then
// presents it. Nothing in virtio_gpu.c knows about gfxproto.

static struct pci_device device;
static struct gpu_screen gpu;
static struct gfx_screen screen;
static u32 last_seq = 0;

static void virtio_gpud_present(u32 index, const struct gfx_damage *damage,
                                u32 seq) {
  struct gfx_frame_header *h = screen.frame;
  i32 x0 = 0, y0 = 0, x1 = (i32)h->width, y1 = (i32)h->height;
  if (seq == last_seq + 1 && damage->x0 < damage->x1) {
    x0 = damage->x0 < 0 ? 0 : damage->x0;
    y0 = damage->y0 < 0 ? 0 : damage->y0;
    x1 = damage->x1 > x1 ? x1 : damage->x1;
    y1 = damage->y1 > y1 ? y1 : damage->y1;
    // Damage wholly off screen.
    x1 = x1 < x0 ? x0 : x1;
    y1 = y1 < y0 ? y0 : y1;
  }
  last_seq = seq;

  u8 *src = (u8 *)gfx_buffer(h, index);
  u8 *dst = gpu.backing.virt;
  size_t dst_pitch = (size_t)gpu.width * 4;
  for (i32 y = y0; y < y1; y++) {
    memcpy(dst + (size_t)y * dst_pitch + (size_t)x0 * 4,
           src + (size_t)y * h->pitch + (size_t)x0 * 4, (size_t)(x1 - x0) * 4);
  }
  // Nothing below reads the compositor's buffers.
  gfx_screen_presented(seq);

  struct virtio_gpu_rect r = {(u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0)};
  if (!gpu_screen_present(&gpu, r)) {
    LOG("present failed\n");
    exit(1);
  }
}

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: virtio_gpud <pci-path> <serve-path>\n");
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
  LOG("started for %s\n", argv[1]);

  if (!gpu_init(&device)) {
    return 1;
  }
  u32 width;
  u32 height;
  if (!gpu_display_size(0, &width, &height)) {
    return 1;
  }
  if (!gpu_screen_init(&gpu, 0, width, height)) {
    return 1;
  }

  u64 size = gfx_frame_bytes(width, height);
  int frame_od;
  if (ERROR_SUCCESS != (e = sa_shm_create(size, &frame_od))) {
    LOG("frame alloc failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, frame_od, 0,
                   (void **)&screen.frame))) {
    LOG("frame mmap failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  memset(screen.frame, 0, size);
  screen.frame->magic = GFX_FRAME_MAGIC;
  screen.frame->version = GFX_FRAME_VERSION;
  screen.frame->width = width;
  screen.frame->height = height;
  screen.frame->pitch = width * 4;
  screen.frame->flags = GFX_FRAME_PRESENT;
  screen.frame_od = frame_od;
  screen.present = virtio_gpud_present;

  LOG("serving '%s', %ux%u\n", argv[2], width, height);

  gfx_screen_run(serve_reader, &screen, NULL);
}
