// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <frame.h>
#include <kmalloc.h>
#include <mmu.h>
#include <shm.h>
#include <sys/mman.h>

WARN_UNUSED err_t shm_object_create(u64 length, struct object *alloc,
                                    struct object **out) {
  if (0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  u64 pages;
  if (!mmu_frames_for_bytes(length, &pages)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_SHM);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  obj->as.shm.pages = pages;
  lock_init(&obj->as.shm.lock);
  alloc_hold(alloc);
  obj->as.shm.allocator = alloc;
  *out = obj;
  return ERROR_SUCCESS;
}

static WARN_UNUSED err_t grow(struct object *obj, u64 end) {
  if (end <= obj->as.shm.capacity) {
    return ERROR_SUCCESS;
  }
  u64 grown = 2 * obj->as.shm.capacity;
  grown = (grown < end) ? end : grown;
  grown = (grown > obj->as.shm.pages) ? obj->as.shm.pages : grown;
  paddr_t *frames = krecalloc_from(obj->as.shm.allocator, obj->as.shm.frames,
                                   grown, sizeof(paddr_t));
  if (!frames) {
    return ERROR_NO_MEMORY;
  }
  obj->as.shm.frames = frames;
  obj->as.shm.capacity = grown;
  return ERROR_SUCCESS;
}

// All or nothing: a refusal leaves no page of the range newly backed.
static WARN_UNUSED err_t populate(struct object *obj, u64 first, u64 count) {
  TRY(grow(obj, first + count));
  paddr_t *frames = obj->as.shm.frames;
  u64 missing = 0;
  for (u64 i = first; i < first + count; i++) {
    if (!frames[i]) {
      missing++;
    }
  }
  if (0 == missing) {
    return ERROR_SUCCESS;
  }

  struct object *alloc = obj->as.shm.allocator;
  paddr_t *fresh = kmalloc_from(alloc, missing * sizeof(paddr_t));
  if (!fresh) {
    return ERROR_NO_MEMORY;
  }
  if (!frame_alloc(fresh, missing, alloc)) {
    kfree(fresh);
    return ERROR_NO_MEMORY;
  }
  mmu_zero_frames(fresh, missing);

  u64 next = 0;
  for (u64 i = first; i < first + count; i++) {
    if (!frames[i]) {
      frames[i] = fresh[next++];
    }
  }
  kfree(fresh);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t shm_mmap(struct object *obj, void *addr, size_t length,
                           int prot, int flags, size_t offset,
                           size_t *out_mapped, void **out,
                           struct object *payer) {
  if (!(flags & MAP_SHARED)) {
    return ERROR_MMAP_INVALID_FLAGS;
  }
  if (0 == length || 0 != offset % PAGE_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }
  u64 count;
  if (!mmu_frames_for_bytes(length, &count)) {
    return ERROR_INVALID_ARGUMENT;
  }
  u64 first = offset / PAGE_SIZE;
  if (first >= obj->as.shm.pages || count > obj->as.shm.pages - first) {
    return ERROR_INVALID_ARGUMENT;
  }

  void *r = addr;
  if (flags & MAP_FIXED) {
    TRY(mmu_setup_user_fixed_region(addr, count * PAGE_SIZE, false, 0, NULL));
  } else {
    TRY(mmu_setup_user_random_region(addr, count * PAGE_SIZE, false, 0, NULL,
                                     &r));
  }
  lock_acquire(&obj->as.shm.lock);
  err_t e;
  if (ERROR_SUCCESS != (e = populate(obj, first, count))) {
    lock_release(&obj->as.shm.lock);
    return e;
  }
  if (!mmu_map_frame_array_to_region(
          &obj->as.shm.frames[first], count, r,
          mmu_prot_flags(prot) | MMU_FLAG_USER | MMU_FLAG_SHARED, payer)) {
    lock_release(&obj->as.shm.lock);
    return ERROR_NO_MEMORY;
  }
  lock_release(&obj->as.shm.lock);
  ASSIGN_PTR(out_mapped, count * PAGE_SIZE);
  ASSIGN_PTR(out, r);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t shm_frames(struct object *obj, u64 first, u64 count,
                             paddr_t *out) {
  if (first >= obj->as.shm.pages || count > obj->as.shm.pages - first) {
    return ERROR_INVALID_ARGUMENT;
  }
  lock_acquire(&obj->as.shm.lock);
  err_t e;
  if (ERROR_SUCCESS != (e = populate(obj, first, count))) {
    lock_release(&obj->as.shm.lock);
    return e;
  }
  for (u64 i = 0; i < count; i++) {
    out[i] = obj->as.shm.frames[first + i];
  }
  lock_release(&obj->as.shm.lock);
  return ERROR_SUCCESS;
}

void shm_close(struct object *obj) {
  for (u64 i = 0; i < obj->as.shm.capacity; i++) {
    if (obj->as.shm.frames[i]) {
      frame_free(obj->as.shm.frames[i]);
    }
  }
  kfree(obj->as.shm.frames);
  alloc_release(obj->as.shm.allocator);
}
