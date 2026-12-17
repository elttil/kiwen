// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <log.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "virtio.h"

#define LOG(fmt, ...) logmsg("libvirtio", fmt, ##__VA_ARGS__)

static void write64(volatile le64 *reg, u64 value) {
  volatile le32 *half = (volatile le32 *)reg;
  half[0] = (u32)value;
  half[1] = (u32)(value >> 32);
}

static u16 used_idx(struct virtq_ctx *q) {
  u16 idx = *(volatile le16 *)&q->used->idx;
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
  return idx;
}

#define ALIGN_UP(x, a) (((x) + (a) - 1) & ~((size_t)(a) - 1))

// Split virtqueue alignment: desc 16, avail 2, used 4. The +1 entries are
// used_event/avail_event, read only with VIRTIO_F_EVENT_IDX.
static size_t virtq_avail_offset(u16 n) {
  return sizeof(struct virtq_desc) * n;
}
static size_t virtq_used_offset(u16 n) {
  return ALIGN_UP(virtq_avail_offset(n) + sizeof(struct virtq_avail) +
                      sizeof(le16) * (n + 1),
                  4);
}
static size_t virtq_size(u16 n) {
  return virtq_used_offset(n) + sizeof(struct virtq_used) +
         sizeof(struct virtq_used_elem) * n + sizeof(le16);
}
_Static_assert(sizeof(struct virtq_desc) == 16, "");
_Static_assert(sizeof(struct virtq_avail) == 4, "");
_Static_assert(sizeof(struct virtq_used) == 4, "");
_Static_assert(sizeof(struct virtq_used_elem) == 8, "");

void virtq_add_free(struct virtq_ctx *ctx, u16 id) {
  ctx->desc[id].next = ctx->free_head;
  ctx->free_head = id;
  ctx->num_free++;
}

bool virtq_pop_free(struct virtq_ctx *ctx, u16 *out_id) {
  if (0 == ctx->num_free) {
    return false;
  }

  *out_id = ctx->free_head;
  ctx->free_head = ctx->desc[ctx->free_head].next;
  ctx->num_free--;
  return true;
}

u8 *virtq_get_address(struct virtq_ctx *ctx, u16 id) {
  return (u8 *)ctx->data_dma.virt + ctx->buffer_size * id;
}

bool virtq_get_used_chain(struct virtq_ctx *ctx, u16 *out_id, u32 *out_len) {
  if (ctx->last_used == used_idx(ctx)) {
    return false;
  }
  struct virtq_used_elem *e =
      &ctx->used->ring[ctx->last_used % ctx->queue_size];
  u32 id = e->id;
  u32 len = e->len;
  ctx->last_used++;
  if (id >= ctx->queue_size) {
    LOG("queue %u: device used descriptor %u of %u\n", ctx->index, id,
        (unsigned)ctx->queue_size);
    virtio_device_fault(ctx->ctx);
  }
  *out_id = id;
  *out_len = len;
  return true;
}

bool virtq_get_used(struct virtq_ctx *ctx, u16 *out_id, u8 **out_buf,
                    u32 *out_len) {
  u16 id;
  u32 len;
  if (!virtq_get_used_chain(ctx, &id, &len)) {
    return false;
  }
  if (len > ctx->buffer_size) {
    LOG("queue %u: device used %u bytes of a %u-byte buffer\n", ctx->index, len,
        (unsigned)ctx->buffer_size);
    virtio_device_fault(ctx->ctx);
  }
  *out_id = id;
  *out_buf = virtq_get_address(ctx, id);
  *out_len = len;
  return true;
}

void virtq_refill(struct virtq_ctx *ctx) {
  u16 id;
  u8 *buf;
  u32 len;
  while (virtq_get_used(ctx, &id, &buf, &len)) {
    virtq_add_free(ctx, id);
  }
}

void virtq_push(struct virtq_ctx *ctx, u16 id) {
  ctx->avail->ring[ctx->avail->idx % ctx->queue_size] = id;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  ctx->avail->idx++;
}

void virtq_kick(struct virtq_ctx *ctx) {
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  // Read after the fence: a device clearing the flag looks at avail->idx
  // once more, and has to see what virtq_push() stored.
  if (*(volatile le16 *)&ctx->used->flags & VIRTQ_USED_F_NO_NOTIFY) {
    return;
  }
  *ctx->notify = ctx->index;
}

void virtq_set_interrupts(struct virtq_ctx *ctx, bool enabled) {
  ctx->avail->flags = enabled ? 0 : VIRTQ_AVAIL_F_NO_INTERRUPT;
  // A caller that enables and then looks at the used ring must not read an
  // index older than this store.
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

bool virtq_set_msix_entry(struct virtio_ctx *ctx, u16 queue, u16 entry) {
  volatile struct virtio_pci_common_cfg *cfg = ctx->virtio_cfg;
  cfg->queue_select = queue;
  cfg->queue_msix_vector = entry;
  return entry == cfg->queue_msix_vector;
}

void virtq_limit_size(struct virtio_ctx *ctx, u16 queue, u16 max) {
  volatile struct virtio_pci_common_cfg *cfg = ctx->virtio_cfg;
  cfg->queue_select = queue;
  if (cfg->queue_size > max) {
    cfg->queue_size = max;
  }
}

// The rings of queue `queue`, as long as the device makes it, with every
// descriptor free and describing nothing. Not enabled yet.
static err_t virtq_alloc_rings(struct virtio_ctx *ctx, u16 queue,
                               struct virtq_ctx *q) {
  q->ctx = ctx;
  q->index = queue;
  volatile struct virtio_pci_common_cfg *cfg = ctx->virtio_cfg;
  cfg->queue_select = queue;
  u16 n = cfg->queue_size;
  if (0 == n) {
    return ERROR_GENERIC_TODO;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_dma_alloc(ctx->device, virtq_size(n),
                                          PCI_DMA_LIMIT_64BIT, &q->dma))) {
    LOG("queue %u pci_dma_alloc failed: %s (%d)\n", queue, error_name(e), e);
    return e;
  }
  q->queue_size = n;
  q->buffer_size = 0;
  q->last_used = 0;
  q->num_free = 0;

  u8 *base = q->dma.virt;
  q->desc = (struct virtq_desc *)base;
  q->avail = (struct virtq_avail *)(base + virtq_avail_offset(n));
  q->used = (struct virtq_used *)(base + virtq_used_offset(n));
  q->avail->flags = VIRTQ_AVAIL_F_NO_INTERRUPT;

  for (u16 i = 0; i < n; i++) {
    virtq_add_free(q, i);
  }
  return ERROR_SUCCESS;
}

// Tells the device where the rings are, and turns the queue on.
static void virtq_enable(struct virtq_ctx *q) {
  volatile struct virtio_pci_common_cfg *cfg = q->ctx->virtio_cfg;
  u16 n = (u16)q->queue_size;
  cfg->queue_select = q->index;
  write64(&cfg->queue_desc, q->dma.device_addr);
  write64(&cfg->queue_driver, q->dma.device_addr + virtq_avail_offset(n));
  write64(&cfg->queue_device, q->dma.device_addr + virtq_used_offset(n));
  q->notify = (volatile le16 *)(q->ctx->notify_base +
                                cfg->queue_notify_off * q->ctx->notify_mult);
  cfg->queue_enable = 1;
}

err_t virtq_init_rings(struct virtio_ctx *ctx, u16 queue, struct virtq_ctx *q) {
  err_t e;
  if (ERROR_SUCCESS != (e = virtq_alloc_rings(ctx, queue, q))) {
    return e;
  }
  virtq_enable(q);
  return ERROR_SUCCESS;
}

err_t virtq_init(struct virtio_ctx *ctx, u16 queue, struct virtq_ctx *q,
                 size_t buffer_size, u16 desc_flags) {
  err_t e;
  if (ERROR_SUCCESS != (e = virtq_alloc_rings(ctx, queue, q))) {
    return e;
  }
  u16 n = (u16)q->queue_size;
  if (ERROR_SUCCESS != (e = pci_dma_alloc(ctx->device, n * buffer_size,
                                          PCI_DMA_LIMIT_64BIT, &q->data_dma))) {
    LOG("pci_dma_alloc failed: %s (%d)\n", error_name(e), e);
    return e;
  }
  q->buffer_size = buffer_size;

  for (u16 i = 0; i < n; i++) {
    q->desc[i].addr = q->data_dma.device_addr + buffer_size * i;
    q->desc[i].len = buffer_size;
    q->desc[i].flags = desc_flags;
  }
  virtq_enable(q);
  return ERROR_SUCCESS;
}

void virtio_reset(struct virtio_ctx *ctx) {
  do {
    ctx->virtio_cfg->device_status = 0;
  } while (0 != ctx->virtio_cfg->device_status);
  ctx->virtio_cfg->device_status |= VIRTIO_STATUS_ACKNOWLEDGE;
  ctx->virtio_cfg->device_status |= VIRTIO_STATUS_DRIVER;
}

bool virtio_init(struct virtio_ctx *ctx, struct pci_device *device) {
  *ctx = (struct virtio_ctx){.device = device};
  err_t e;
  u8 mapped_bars = 0;
  u8 found_types = 0;
  u8 cap_pointer;
  if (ERROR_SUCCESS != pci_read8(device, 0x34, &cap_pointer)) {
    return false;
  }
  cap_pointer &= ~3;
  for (u8 cp; 0 != cap_pointer; cap_pointer = cp) {
    u32 entry;
    if (ERROR_SUCCESS != pci_read32(device, cap_pointer, &entry)) {
      goto unmap;
    }
    u8 id = entry & 0xFF;
    cp = ((entry >> 8) & 0xFF) & (~3);
    u8 cfg_type = (entry >> 3 * 8) & 0xFF;
    if (id != 0x09) {
      continue;
    }
    if (!(1 == cfg_type || 2 == cfg_type || 3 == cfg_type || 4 == cfg_type)) {
      continue;
    }
    if (found_types & (1u << cfg_type)) {
      continue;
    }
    if (ERROR_SUCCESS !=
        pci_read32(device, cap_pointer + sizeof(u32), &entry)) {
      goto unmap;
    }
    u8 n = entry & 0xFF;
    if (n >= 6) {
      continue;
    }
    u32 offset;
    u32 length;
    if (ERROR_SUCCESS != pci_read32(device, cap_pointer + 8, &offset) ||
        ERROR_SUCCESS != pci_read32(device, cap_pointer + 12, &length)) {
      goto unmap;
    }
    u64 bar_size;
    if (ERROR_SUCCESS != (e = pci_bar_size(device, n, &bar_size))) {
      LOG("BAR%u size failed: %s (%d)\n", n, error_name(e), e);
      goto unmap;
    }
    if ((u64)offset + length > bar_size) {
      LOG("cfg_type %u: 0x%x+0x%x outside BAR%u (0x%lx bytes)\n", cfg_type,
          offset, length, n, (unsigned long)bar_size);
      goto unmap;
    }
    bool was_mapped = NULL != device->bar[n];
    void *mapping;
    if (ERROR_SUCCESS != (e = pci_map_bar(device, n, &mapping))) {
      LOG("failed to map BAR%u: %s (%d)\n", n, error_name(e), e);
      goto unmap;
    }
    if (!was_mapped) {
      mapped_bars |= 1u << n;
    }
    switch (cfg_type) {
    case 1:
      ctx->virtio_cfg =
          (volatile struct virtio_pci_common_cfg *)((u8 *)mapping + offset);
      break;
    case 2:
      ctx->notify_base = (volatile u8 *)mapping + offset;
      if (ERROR_SUCCESS !=
          pci_read32(device, cap_pointer + 16, &ctx->notify_mult)) {
        goto unmap;
      }
      break;
    case 3:
      ctx->isr_reg = (volatile u8 *)mapping + offset;
      break;
    case 4:
      ctx->device_cfg = (volatile u8 *)mapping + offset;
      break;
    }
    found_types |= 1u << cfg_type;
  }
  if (!ctx->virtio_cfg || !ctx->device_cfg || !ctx->notify_base ||
      !ctx->isr_reg) {
    LOG("Unable to find MMIO\n");
    goto unmap;
  }

  virtio_reset(ctx);
  // After the reset: a device left running by an earlier driver instance
  // still DMAs into that instance's rings.
  if (ERROR_SUCCESS !=
      (e = pci_command_set(device, PCI_COMMAND_BUS_MASTER, 0))) {
    LOG("bus-master enable failed: %s (%d)\n", error_name(e), e);
    goto unmap;
  }
  return true;
unmap:
  for (u8 i = 0; i < 6; i++) {
    if (mapped_bars & (1u << i)) {
      UNUSED(pci_unmap_bar(device, i));
    }
  }
  ctx->virtio_cfg = NULL;
  ctx->notify_base = NULL;
  ctx->isr_reg = NULL;
  ctx->device_cfg = NULL;
  return false;
}

void virtio_device_fault(struct virtio_ctx *ctx) {
  LOG("device broke the virtio contract, exiting\n");
  // Stops the device's DMA into rings that exit() frees.
  ctx->virtio_cfg->device_status = 0;
  exit(1);
}

void virtio_driver_ok(struct virtio_ctx *ctx) {
  ctx->virtio_cfg->device_status |= VIRTIO_STATUS_DRIVER_OK;
}

// One field per call: the spec requires accesses of the field's own width.
void virtio_read_device_cfg(struct virtio_ctx *ctx, size_t offset, void *out,
                            size_t len) {
  volatile u8 *src = (volatile u8 *)ctx->device_cfg + offset;
  u8 generation;
  do {
    generation = ctx->virtio_cfg->config_generation;
    if (2 == len) {
      u16 v = *(volatile le16 *)src;
      memcpy(out, &v, 2);
    } else if (4 == len) {
      u32 v = *(volatile le32 *)src;
      memcpy(out, &v, 4);
    } else if (8 == len) {
      u32 v[2] = {((volatile le32 *)src)[0], ((volatile le32 *)src)[1]};
      memcpy(out, v, 8);
    } else {
      for (size_t i = 0; i < len; i++) {
        ((u8 *)out)[i] = src[i];
      }
    }
  } while (generation != ctx->virtio_cfg->config_generation);
}

static u64 virtio_device_features(struct virtio_ctx *ctx) {
  volatile struct virtio_pci_common_cfg *cfg = ctx->virtio_cfg;
  cfg->device_feature_select = 0;
  u64 features = cfg->device_feature;
  cfg->device_feature_select = 1;
  features |= (u64)cfg->device_feature << 32;
  return features;
}

static void virtio_set_driver_features(struct virtio_ctx *ctx, u64 features) {
  volatile struct virtio_pci_common_cfg *cfg = ctx->virtio_cfg;
  cfg->driver_feature_select = 0;
  cfg->driver_feature = (u32)features;
  cfg->driver_feature_select = 1;
  cfg->driver_feature = (u32)(features >> 32);
}

bool virtio_negotiate(struct virtio_ctx *ctx, u64 required, u64 optional,
                      u64 *negotiated) {
  volatile struct virtio_pci_common_cfg *cfg = ctx->virtio_cfg;
  required |= VIRTIO_FEATURE(VIRTIO_F_VERSION_1);

  u64 offered = virtio_device_features(ctx);
  if (required != (offered & required)) {
    LOG("device lacks required features: 0x%lx\n",
        (unsigned long)(required & ~offered));
    cfg->device_status |= VIRTIO_STATUS_FAILED;
    return false;
  }

  u64 accepted = offered & (required | optional);
  virtio_set_driver_features(ctx, accepted);
  cfg->device_status |= VIRTIO_STATUS_FEATURES_OK;
  if (!(cfg->device_status & VIRTIO_STATUS_FEATURES_OK)) {
    LOG("device rejected features 0x%lx\n", (unsigned long)accepted);
    cfg->device_status |= VIRTIO_STATUS_FAILED;
    return false;
  }
  *negotiated = accepted;
  return true;
}
