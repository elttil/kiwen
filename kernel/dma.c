// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <atomic.h>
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
  // Frees the frames, which credits whoever frame_alloc() charged for them -
  // the owner travels with the frame, so nothing here has to know.
  mmu_dma_free(obj->as.dma.physical, obj->as.dma.size);
  object_release(obj->as.dma.allocator);
  obj->as.dma.allocator = NULL;
  if (device) {
    object_release(device);
  }
}

// `length` is the caller's request and is deliberately not what gets
// mapped: a DMA object is an all-or-nothing region, and a client that has
// not read its header yet cannot know the size. `out_mapped` is how much
// really went in, which is what task_mmap() has to record - a mapping whose
// recorded length is shorter than its PTEs leaves the remainder to be found
// by task_delete_maps()'s sweep and freed while this object still owns it.
WARN_UNUSED err_t dma_mmap(struct object *obj, void *addr, size_t length,
                           int prot, int flags, size_t offset,
                           size_t *out_mapped, void **out) {
  (void)length;
  (void)flags;
  (void)offset;

  void *r;
  TRY(mmu_setup_user_random_region(addr, obj->as.dma.size, false, 0,
                                   obj->as.dma.allocator, &r));
  r = mmu_map_frames_to_region(obj->as.dma.physical, obj->as.dma.size, r,
                               mmu_prot_flags(prot) | MMU_FLAG_USER |
                                   MMU_FLAG_SHARED);
  if (!r) {
    return ERROR_NO_MEMORY;
  }
  ASSIGN_PTR(out_mapped, obj->as.dma.size);
  ASSIGN_PTR(out, r);
  return ERROR_SUCCESS;
}

// No separate kmalloc'd internal struct anymore - the physical
// address/size live inline in the object's own union (see object.h),
// one fewer allocation+free pair per dma_alloc()/close().
struct object *dma_alloc(size_t size, struct object *alloc) {
  // The aligned size is what the object owns, and what it records:
  // dma_mmap() maps that many bytes and mmu_dma_free() frees that many.
  u64 frames;
  if (!mmu_frames_for_bytes(size, &frames)) {
    return NULL;
  }
  size_t owned = (size_t)(frames * PAGE_SIZE);

  paddr_t physical = mmu_dma_alloc(owned, alloc);
  if (!physical) {
    return NULL;
  }

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_DMA);
  if (!obj) {
    mmu_dma_free(physical, owned);
    return NULL;
  }
  obj->as.dma.physical = physical;
  obj->as.dma.size = owned;
  atomic_fetch_add_u32(&alloc->references, 1);
  obj->as.dma.allocator = alloc;
  return obj;
}
