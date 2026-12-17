// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef VIRTIO_H
#define VIRTIO_H
#include <error.h>
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

#include "../libpci/pci_client.h"
#include "virtio_queue.h"

struct virtio_pci_common_cfg {
  /* About the whole device. */
  le32 device_feature_select; /* read-write */
  le32 device_feature;        /* read-only for driver */
  le32 driver_feature_select; /* read-write */
  le32 driver_feature;        /* read-write */
  le16 msix_config;           /* read-write */
  le16 num_queues;            /* read-only for driver */
  u8 device_status;           /* read-write */
  u8 config_generation;       /* read-only for driver */

  /* About a specific virtqueue. */
  le16 queue_select;      /* read-write */
  le16 queue_size;        /* read-write */
  le16 queue_msix_vector; /* read-write */
  le16 queue_enable;      /* read-write */
  le16 queue_notify_off;  /* read-only for driver */
  le64 queue_desc;        /* read-write */
  le64 queue_driver;      /* read-write */
  le64 queue_device;      /* read-write */
};

#define VIRTIO_STATUS_ACKNOWLEDGE 1
#define VIRTIO_STATUS_DRIVER 2
#define VIRTIO_STATUS_DRIVER_OK 4
#define VIRTIO_STATUS_FEATURES_OK 8
#define VIRTIO_STATUS_FAILED 128

#define VIRTIO_FEATURE(bit) (1ull << (bit))

#define VIRTIO_F_VERSION_1 32

struct virtio_ctx {
  struct pci_device *device;
  volatile struct virtio_pci_common_cfg *virtio_cfg;
  volatile void *device_cfg;
  volatile u8 *notify_base;
  u32 notify_mult;
  volatile u8 *isr_reg;
};

struct virtq_ctx {
  struct virtio_ctx *ctx;
  struct pci_dma dma;
  size_t queue_size;
  size_t buffer_size;
  u16 index;

  u16 last_used;
  u16 free_head;
  u16 num_free;

  struct virtq_desc *desc;
  struct virtq_avail *avail;
  struct virtq_used *used;
  volatile le16 *notify;
  struct pci_dma data_dma;
};

bool virtio_init(struct virtio_ctx *ctx, struct pci_device *device);
void virtio_reset(struct virtio_ctx *ctx);
bool virtio_negotiate(struct virtio_ctx *ctx, u64 required, u64 optional,
                      u64 *negotiated);
void virtio_driver_ok(struct virtio_ctx *ctx);
void virtio_read_device_cfg(struct virtio_ctx *ctx, size_t offset, void *out,
                            size_t len);
void virtio_device_fault(struct virtio_ctx *ctx) __attribute__((noreturn));

err_t virtq_init(struct virtio_ctx *ctx, u16 queue, struct virtq_ctx *q,
                 size_t buffer_size, u16 desc_flags);
// The rings only: every descriptor starts free and describes no memory, and
// the caller fills in each one's addr, len, flags and next before pushing
// it. virtq_get_address() and virtq_get_used() mean nothing on such a queue;
// finished requests come back through virtq_get_used_chain().
err_t virtq_init_rings(struct virtio_ctx *ctx, u16 queue, struct virtq_ctx *q);
void virtq_add_free(struct virtq_ctx *ctx, u16 id);
bool virtq_pop_free(struct virtq_ctx *ctx, u16 *out_id);
u8 *virtq_get_address(struct virtq_ctx *ctx, u16 id);
bool virtq_get_used(struct virtq_ctx *ctx, u16 *out_id, u8 **out_buf,
                    u32 *out_len);
// The next chain the device has finished: the id of its first descriptor,
// and how many bytes the device wrote into it. False if there is none.
bool virtq_get_used_chain(struct virtq_ctx *ctx, u16 *out_id, u32 *out_len);
void virtq_refill(struct virtq_ctx *ctx);
void virtq_push(struct virtq_ctx *ctx, u16 id);
void virtq_kick(struct virtq_ctx *ctx);
void virtq_set_interrupts(struct virtq_ctx *ctx, bool enabled);
// Before virtq_init() enables the queue. False if the device refused it.
bool virtq_set_msix_entry(struct virtio_ctx *ctx, u16 queue, u16 entry);
// Before virtq_init(), which takes whatever size the queue has: a queue of
// more than `max` descriptors, a power of two, is shrunk to `max`.
void virtq_limit_size(struct virtio_ctx *ctx, u16 queue, u16 max);
#endif
