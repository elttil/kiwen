// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <kheap.h>
#include <kmalloc.h>
#include <mmu.h>
#include <stdint.h>
#include <string.h>

// This is sqrt(SIZE_MAX+1), as s1*s2 <= SIZE_MAX
// if both s1 < MUL_NO_OVERFLOW and s2 < MUL_NO_OVERFLOW
#define MUL_NO_OVERFLOW ((size_t)1 << (sizeof(size_t) * 4))
static inline bool is_multiplication_safe(size_t a, size_t b) {
  if ((a >= MUL_NO_OVERFLOW || b >= MUL_NO_OVERFLOW) && a > 0 &&
      SIZE_MAX / a < b) {
    return false;
  }
  return true;
}

void kmalloc_init(void) {
  // TODO: virtual memory initialization depends on this; it belongs there.
  ksbrk(0x1000, &kernel_allocator);
}

static void *int_kmalloc(struct object *alloc, size_t s) {
  sa_assert_check(alloc);

  // A refusal is the answer, never a cue to try the other tier: kheap
  // refuses when `alloc` is out of budget.
  return (s <= KHEAP_MAX_OBJECT) ? kheap_alloc(alloc, s)
                                 : mmu_alloc_kernel_with_guardpage(s, alloc);
}

void kfree(const void *ptr) {
  void *p = (void *)(vaddr_t)ptr;
  if (!p) {
    return;
  }

  if (kheap_free(p)) {
    return;
  }
#ifndef KERNEL_RELEASE
  size_t off = (vaddr_t)p % PAGE_SIZE;
  memset((u8 *)p - off, 0x41, mmu_get_kernel_guardpage_allocation_size(p));
#endif
  mmu_free_kernel_guardpage_allocation(p);
}

void *kmalloc_from(struct object *alloc, size_t s) {
  void *rc = int_kmalloc(alloc, s);
  if (!rc) {
    return NULL;
  }
#ifndef KERNEL_RELEASE
  memset(rc, 0x41, s);
#endif
  return rc;
}

static size_t get_mem_size(void *ptr) {
  if (!ptr) {
    return 0;
  }
  if (kheap_owns(ptr)) {
    return kheap_object_size(ptr);
  }
  return mmu_get_kernel_guardpage_allocation_size(ptr) -
         ((vaddr_t)ptr % PAGE_SIZE);
}

void *krecalloc_from(struct object *alloc, void *ptr, size_t nelem,
                     size_t elsize) {
  if (!is_multiplication_safe(nelem, elsize)) {
    return NULL;
  }
  if (!ptr) {
    return kcalloc_from(alloc, nelem, elsize);
  }
  size_t new_size = nelem * elsize;
  if (new_size < get_mem_size(ptr)) {
    return ptr;
  }
  void *rc = int_kmalloc(alloc, new_size);
  if (!rc) {
    return NULL;
  }
  // The whole slot: a later grow that fits in it returns it as it is.
  memset(rc, 0, get_mem_size(rc));
  memcpy(rc, ptr, get_mem_size(ptr));
  kfree(ptr);
  return rc;
}

void *kcalloc_from(struct object *alloc, size_t nelem, size_t elsize) {
  if (!is_multiplication_safe(nelem, elsize)) {
    return NULL;
  }
  void *rc = int_kmalloc(alloc, nelem * elsize);
  if (!rc) {
    return NULL;
  }
  memset(rc, 0, get_mem_size(rc));
  return rc;
}
