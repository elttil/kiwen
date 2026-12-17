// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dma.h>
#include <mmu.h>
#include <pci.h>
#include <task.h>

void dma_close(struct object *obj) {
  struct object *device = obj->as.dma.device;
  // Untranslated, the device reaches the frames until its teardown, which
  // has to come first if this holds the last reference.
  if (device) {
    if (!pci_dma_unmap(device, obj->as.dma.device_address, obj->as.dma.size)) {
      object_release(device);
      device = NULL;
    }
  }
  mmu_dma_free(obj->as.dma.physical, obj->as.dma.size);
  if (device) {
    object_release(device);
  }
}

void dma_map_close(struct object *obj) {
  struct object *device = obj->as.dma_map.device;
  // As dma_close(): untranslated, the device reaches the frames until its
  // teardown, which has to come first if this holds the last reference.
  if (!pci_dma_unmap(device, obj->as.dma_map.device_address,
                     obj->as.dma_map.size)) {
    object_release(device);
    device = NULL;
  }
  object_release(obj->as.dma_map.shm);
  if (device) {
    object_release(device);
  }
}

// Maps the whole object whatever `length` asks for; `out_mapped` is what went
// in, and what task_mmap() must record.
WARN_UNUSED err_t dma_mmap(struct object *obj, void *addr, size_t length,
                           int prot, int flags, size_t offset,
                           size_t *out_mapped, void **out,
                           struct object *payer) {
  (void)length;
  (void)flags;
  (void)offset;

  void *r;
  TRY(mmu_setup_user_random_region(addr, obj->as.dma.size, false, 0, NULL, &r));
  r = mmu_map_frames_to_region(
      obj->as.dma.physical, obj->as.dma.size, r,
      mmu_prot_flags(prot) | MMU_FLAG_USER | MMU_FLAG_SHARED, payer);
  if (!r) {
    return ERROR_NO_MEMORY;
  }
  ASSIGN_PTR(out_mapped, obj->as.dma.size);
  ASSIGN_PTR(out, r);
  return ERROR_SUCCESS;
}

struct object *dma_alloc(size_t size, struct object *alloc) {
  u64 frames;
  if (!mmu_frames_for_bytes(size, &frames)) {
    return NULL;
  }
  size_t owned = (size_t)(frames * PAGE_SIZE);

  paddr_t physical;
  if (!mmu_dma_alloc(owned, alloc, &physical)) {
    return NULL;
  }

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_DMA);
  if (!obj) {
    mmu_dma_free(physical, owned);
    return NULL;
  }
  obj->as.dma.physical = physical;
  obj->as.dma.size = owned;
  return obj;
}
