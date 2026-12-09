// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <atomic.h>
#include <error.h>
#include <kheap.h>
#include <kmalloc.h>
#include <kprintf.h>
#include <math.h>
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

int kmalloc_init(void) {
  // TODO: This should not be here, but is required for virtual memory
  // initialization (so it really really shouldn't be here).
  ksbrk(0x1000, &kernel_allocator);
  return 1;
}

// Fault injection for the allocation-failure paths, which no boot
// reaches on its own. Zero disables it; any other value is the ordinal of
// the one int_kmalloc() call that will return NULL instead of memory.
//
// A variable rather than a #define so a sweep can set it from gdb
// (`set var kmalloc_fault_at = N`) without a rebuild per N. Nothing in
// userland can reach it.
// How many consecutive allocations to refuse from kmalloc_fault_at. One
// is a transient failure; a large number is real exhaustion, and is what
// it takes to reach an error path that allocates on its own - pci.c's
// assert(list_object_add(...)) needs the _init() before it to have failed
// too, because _add() only allocates when it has to grow.
u64 kmalloc_fault_at = 0;
u64 kmalloc_fault_count = 1;
static u64 kmalloc_ordinal = 0;

u64 kmalloc_ordinal_get(void) {
  return atomic_load_u64(&kmalloc_ordinal);
}

void dump_backtrace(u32 max_frames);
// `alloc` pays for whichever tier this lands in: kheap charges it per
// page, and the guard-paged tier charges it per page through
// mmu_allocate_region().
static void *int_kmalloc(struct object *alloc, size_t s) {
  sa_assert_check(alloc);

  u64 ordinal = atomic_fetch_add_u64(&kmalloc_ordinal, 1) + 1;
  // Says out loud what this build will refuse, so a sweep can tell a
  // boot that tested the ordinal it asked for from one that booted a
  // stale ISO and passed for the wrong reason.
  if (1 == ordinal && 0 != kmalloc_fault_at) {
    kprintf("[kmalloc fault] armed at %lu for %lu allocation(s)\n",
            (unsigned long)kmalloc_fault_at,
            (unsigned long)kmalloc_fault_count);
  }
  if (0 != kmalloc_fault_at && ordinal >= kmalloc_fault_at &&
      ordinal < kmalloc_fault_at + kmalloc_fault_count) {
    // A backtrace rather than __builtin_return_address(), which only ever
    // names the wrapper - kcalloc_from() reaches here several frames down.
    kprintf("[kmalloc fault] refused allocation %lu of %lu bytes\n",
            (unsigned long)ordinal, (unsigned long)s);
    dump_backtrace(12);
    return NULL;
  }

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

  if (kheap_owns(p)) {
    kheap_free(p);
    return;
  }
  size_t off = (vaddr_t)p % PAGE_SIZE;
  memset((u8 *)p - off, 0x41, mmu_get_kernel_guardpage_allocation_size(p));
  mmu_free_kernel_guardpage_allocation(p);
}

void *kmalloc_from(struct object *alloc, size_t s) {
  void *rc = int_kmalloc(alloc, s);
  if (!rc) {
    return NULL;
  }
  memset(rc, 0x41, s);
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
  size_t l = get_mem_size(ptr);
  size_t to_copy = min(l, new_size);
  // The whole slot: a later grow that fits in it returns it as it is.
  memset(rc, 0, get_mem_size(rc));
  memcpy(rc, ptr, to_copy);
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
