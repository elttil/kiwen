// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <typedefs.h>

#include "../libdisplay/display_server.h"
#include "../libpci/pci_client.h"
#include "virtio_gpu.h"

#define LOG(fmt, ...) logmsg("virtio_gpud", fmt, ##__VA_ARGS__)

// A virtio-gpu scanout as a display driver (see display_server.h). The
// compositor draws straight into the backings of the gpu_screen's resources.
// Nothing in virtio_gpu.c knows about the display protocol.

static struct pci_device device;
static struct gpu_screen gpu;
static struct display_server screen;

static bool virtio_gpud_create(u32 index, struct display_server_buffer *out) {
  if (!gpu_buffer_create(&gpu, index)) {
    return false;
  }
  out->od = gpu.buffers[index].backing.od;
  out->pitch = gpu.width * 4;
  out->size = gpu.buffers[index].backing.size;
  return true;
}

static void virtio_gpud_destroy(u32 index) {
  if (!gpu_buffer_destroy(&gpu, index)) {
    LOG("destroying buffer %u failed\n", index);
    exit(1);
  }
}

static void virtio_gpud_present(u32 index, struct display_damage damage) {
  struct virtio_gpu_rect r = {0, 0, 0, 0};
  if (damage.x0 < damage.x1) {
    if (damage.y0 < damage.y1) {
      r.x = (u32)damage.x0;
      r.y = (u32)damage.y0;
      r.width = (u32)(damage.x1 - damage.x0);
      r.height = (u32)(damage.y1 - damage.y0);
    }
  }
  if (!gpu_screen_present(&gpu, index, r)) {
    LOG("present failed\n");
    exit(1);
  }
  display_server_presented();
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
  gpu_screen_init(&gpu, 0, width, height);

  screen.info.width = width;
  screen.info.height = height;
  screen.info.flags = 0;
  screen.create = virtio_gpud_create;
  screen.destroy = virtio_gpud_destroy;
  screen.present = virtio_gpud_present;

  LOG("serving '%s', %ux%u\n", argv[2], width, height);

  display_server_run(serve_reader, &screen, NULL);
}
