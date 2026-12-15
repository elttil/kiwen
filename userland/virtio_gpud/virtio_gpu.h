// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef VIRTIO_GPU_H
#define VIRTIO_GPU_H
#include <stdbool.h>
#include <typedefs.h>

#include "../libpci/pci_client.h"
#include "../libvirtio/virtio.h"

enum virtio_gpu_ctrl_type {

  /* 2d commands */
  VIRTIO_GPU_CMD_GET_DISPLAY_INFO = 0x0100,
  VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
  VIRTIO_GPU_CMD_RESOURCE_UNREF,
  VIRTIO_GPU_CMD_SET_SCANOUT,
  VIRTIO_GPU_CMD_RESOURCE_FLUSH,
  VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
  VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
  VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING,
  VIRTIO_GPU_CMD_GET_CAPSET_INFO,
  VIRTIO_GPU_CMD_GET_CAPSET,
  VIRTIO_GPU_CMD_GET_EDID,
  VIRTIO_GPU_CMD_RESOURCE_ASSIGN_UUID,
  VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB,
  VIRTIO_GPU_CMD_SET_SCANOUT_BLOB,

  /* 3d commands */
  VIRTIO_GPU_CMD_CTX_CREATE = 0x0200,
  VIRTIO_GPU_CMD_CTX_DESTROY,
  VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
  VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
  VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
  VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
  VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
  VIRTIO_GPU_CMD_SUBMIT_3D,
  VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB,
  VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB,

  /* cursor commands */
  VIRTIO_GPU_CMD_UPDATE_CURSOR = 0x0300,
  VIRTIO_GPU_CMD_MOVE_CURSOR,

  /* success responses */
  VIRTIO_GPU_RESP_OK_NODATA = 0x1100,
  VIRTIO_GPU_RESP_OK_DISPLAY_INFO,
  VIRTIO_GPU_RESP_OK_CAPSET_INFO,
  VIRTIO_GPU_RESP_OK_CAPSET,
  VIRTIO_GPU_RESP_OK_EDID,
  VIRTIO_GPU_RESP_OK_RESOURCE_UUID,
  VIRTIO_GPU_RESP_OK_MAP_INFO,

  /* error responses */
  VIRTIO_GPU_RESP_ERR_UNSPEC = 0x1200,
  VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY,
  VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID,
  VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
  VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID,
  VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
};

#define VIRTIO_GPU_FLAG_FENCE (1 << 0)
#define VIRTIO_GPU_FLAG_INFO_RING_IDX (1 << 1)

struct virtio_gpu_ctrl_hdr {
  le32 type;
  le32 flags;
  le64 fence_id;
  le32 ctx_id;
  u8 ring_idx;
  u8 padding[3];
};

#define VIRTIO_GPU_MAX_SCANOUTS 16

struct virtio_gpu_rect {
  le32 x;
  le32 y;
  le32 width;
  le32 height;
};

struct virtio_gpu_resp_display_info {
  struct virtio_gpu_ctrl_hdr hdr;
  struct virtio_gpu_display_one {
    struct virtio_gpu_rect r;
    le32 enabled;
    le32 flags;
  } pmodes[VIRTIO_GPU_MAX_SCANOUTS];
};

enum virtio_gpu_formats {
  VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM = 1,
  VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM = 2,
  VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM = 3,
  VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM = 4,

  VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM = 67,
  VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM = 68,

  VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM = 121,
  VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM = 134,
};

struct virtio_gpu_resource_create_2d {
  struct virtio_gpu_ctrl_hdr hdr;
  le32 resource_id;
  le32 format;
  le32 width;
  le32 height;
};

struct virtio_gpu_resource_attach_backing {
  struct virtio_gpu_ctrl_hdr hdr;
  le32 resource_id;
  le32 nr_entries;
};

struct virtio_gpu_mem_entry {
  le64 addr;
  le32 length;
  le32 padding;
};

struct virtio_gpu_set_scanout {
  struct virtio_gpu_ctrl_hdr hdr;
  struct virtio_gpu_rect r;
  le32 scanout_id;
  le32 resource_id;
};

struct virtio_gpu_transfer_to_host_2d {
  struct virtio_gpu_ctrl_hdr hdr;
  struct virtio_gpu_rect r;
  le64 offset;
  le32 resource_id;
  le32 padding;
};

struct virtio_gpu_resource_unref {
  struct virtio_gpu_ctrl_hdr hdr;
  le32 resource_id;
  le32 padding;
};

struct virtio_gpu_resource_flush {
  struct virtio_gpu_ctrl_hdr hdr;
  struct virtio_gpu_rect r;
  le32 resource_id;
  le32 padding;
};

// One buffer frames are drawn into, and the resource it backs.
struct gpu_buffer {
  // 0 while the buffer does not exist: no resource has id 0.
  u32 resource;
  // 0xXXRRGGBB, width * 4 bytes per row.
  struct pci_dma backing;
  // Where the backing may differ from the resource: what every present
  // since the backing's last transfer changed.
  struct virtio_gpu_rect stale;
};

// Resources on one scanout, each backed by a buffer of its own in our
// memory. A frame is drawn into a buffer, what changed is transferred into
// its resource, and SET_SCANOUT flips to that resource.
struct gpu_screen {
  u32 scanout;
  u32 width;
  u32 height;
  // Indexed by the caller's index for each buffer.
  struct gpu_buffer *buffers;
  u32 n_buffers;
};

bool gpu_init(struct pci_device *device);

// The size the device suggests for `scanout`. False if it is disabled.
bool gpu_display_size(u32 scanout, u32 *out_width, u32 *out_height);

void gpu_screen_init(struct gpu_screen *s, u32 scanout, u32 width, u32 height);

// Creates buffer `index`, which does not exist. False, with nothing left
// behind, when there is no room for it.
bool gpu_buffer_create(struct gpu_screen *s, u32 index);

// Frees buffer `index`, except backing.od, which the caller closes. It is
// not on the scanout.
bool gpu_buffer_destroy(struct gpu_screen *s, u32 index);

// Shows buffer `index`. `damage` is where it differs from the buffer shown
// before it. Returns once the device holds its own copy of the frame, so the
// buffer shown before it may be drawn into again.
bool gpu_screen_present(struct gpu_screen *s, u32 index,
                        struct virtio_gpu_rect damage);

#endif // VIRTIO_GPU_H
