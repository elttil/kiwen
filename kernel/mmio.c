// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <frame.h>
#include <mmio.h>
#include <mmu.h>

WARN_UNUSED err_t mmio_object_create(paddr_t physical, u64 size, u32 cache,
                                     struct object *alloc,
                                     struct object **out) {
  if (0 == size || 0 != physical % PAGE_SIZE || 0 != size % PAGE_SIZE ||
      physical + size < physical || MMIO_CACHE_UNCACHED != cache) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (frame_range_overlaps_ram(physical, size)) {
    return ERROR_PERMISSION_DENIED;
  }
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_MMIO);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  obj->as.mmio.physical = physical;
  obj->as.mmio.size = size;
  *out = obj;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t mmio_mmap(struct object *obj, void *addr, size_t length,
                            int prot, int flags, size_t offset,
                            size_t *out_mapped, void **out,
                            struct object *payer) {
  (void)flags;

  size_t limit = obj->as.mmio.size;
  if (0 == length || 0 != offset % PAGE_SIZE || offset > limit ||
      length > limit - offset) {
    return ERROR_INVALID_ARGUMENT;
  }
  length = align_up_int(length, PAGE_SIZE);
  paddr_t physical = obj->as.mmio.physical + offset;

  void *r;
  TRY(mmu_setup_user_random_region(addr, length, false, 0, NULL, &r));
  r = mmu_map_frames_to_region(physical, length, r,
                               mmu_prot_flags(prot) | MMU_FLAG_USER |
                                   MMU_FLAG_PCD | MMU_FLAG_SHARED,
                               payer);
  if (!r) {
    return ERROR_NO_MEMORY;
  }
  ASSIGN_PTR(out_mapped, length);
  ASSIGN_PTR(out, r);
  return ERROR_SUCCESS;
}
