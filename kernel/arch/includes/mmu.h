// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef MMU_H
#define MMU_H
#include <error.h>
#include <kernel_stack.h>
#include <rwlock.h>
#include <stdbool.h>
#include <stddef.h>
#include <sv.h>
#include <sys/mman.h>
#include <task.h>
#include <typedefs.h>

#define MMU_FLAG_PRESENT ((u64)1 << 0)
#define MMU_FLAG_RW ((u64)1 << 1)
#define MMU_FLAG_USER ((u64)1 << 2)
#define MMU_FLAG_PCD ((u64)1 << 4)
// AVL Flags (See AMD64 Manual Section 5.4 Page-Translation-Table Entry
// Fields (page 152)
#define MMU_FLAG_FAKE_ALLOCATION ((u64)1 << 9)
#define MMU_FLAG_SHARED ((u64)1 << 10)
// A guard page: never PRESENT, so every access to it faults, but the PTE
// still claims the virtual address - any "is this region free" test, and
// any page-table reclaim, has to read a GUARD entry as occupied.
#define MMU_FLAG_GUARD ((u64)1 << 11)
// An unmapped kernel page some core may still translate: never PRESENT, and
// claims the address as GUARD does until every core has flushed.
#define MMU_FLAG_STALE ((u64)1 << 8)

// Nothing in userland maps below this, so a kernel NULL dereference faults
#define MMU_USER_SPACE_FLOOR ((vaddr_t)0x10000)

// What a user mapping's `prot` adds to its PTEs.
static inline u64 mmu_prot_flags(int prot) {
  return (prot & PROT_WRITE) ? MMU_FLAG_RW : 0;
}
#define MMU_USER_MAP_LIMIT ((vaddr_t)0xF000000000ULL)

#define align_up_int(address, alignment)                                       \
  ((0 == ((u64)(address)) % ((u64)(alignment)))                                \
       ? (address)                                                             \
       : (u64)((((u64)(address)) - ((u64)(address) % (alignment))) +           \
               ((u64)(alignment))))

#define align_up_ptr(address, alignment)                                       \
  ((0 == ((vaddr_t)(address)) % ((vaddr_t)(alignment)))                        \
       ? (address)                                                             \
       : (void *)((((vaddr_t)(address)) -                                      \
                   ((vaddr_t)(address) % (alignment))) +                       \
                  ((vaddr_t)(alignment))))

#define align_next_ptr(address, alignment)                                     \
  (void *)((((vaddr_t)(address)) - ((vaddr_t)(address) % (alignment))) +       \
           ((vaddr_t)(alignment)))

#define PAGE_SIZE 0x1000

// Frames `size` bytes needs, or false when align_up_int() above would wrap
// - which it does for every non-aligned size in the last page of the
// address space. A size that cannot be expressed in frames has to be
// refused rather than rounded down: the wrap gives 0, a clamp to one frame
// hides it, and the caller is handed an object that claims to own 2^64
// bytes backed by one page. Zero is the one size that legitimately rounds
// up to a page.
static inline bool mmu_frames_for_bytes(u64 size, u64 *out_frames) {
  if (size > ((u64)-1) - (PAGE_SIZE - 1)) {
    return false;
  }
  u64 frames = align_up_int(size, PAGE_SIZE) / PAGE_SIZE;
  if (0 == frames) {
    frames = 1;
  }
  *out_frames = frames;
  return true;
}

// Every mmu_* call below that takes new frames or new address space names
// the allocator it is for.
struct object;

// One PDT's span, so a range's mappings share its directory tables.
#define MMU_USER_RANGE_SIZE ((vaddr_t)1 << 30)
#define MMU_USER_RANGES 16
struct mmu_user_ranges {
  vaddr_t base[MMU_USER_RANGES]; // 0 is an unused slot
  // Pages unmapped from a full range since it filled.
  u32 freed[MMU_USER_RANGES];
  u32 full;
};

struct PML4T;
struct mmu_directory {
  struct PML4T *pml4t;
  paddr_t physical;
  // Read across each user PTE lookup and the copy that uses it; written across
  // every change to the user half. Before mmu_heap_lock, never after.
  struct rwlock user_lock;
  struct task *user_writer;
  u32 user_write_depth;
  // Where mmu_setup_user_random_region() places user mappings. Under
  // user_lock's write side.
  struct mmu_user_ranges ranges;
};
// A side of dir->user_lock, held until the unlock clears `dir`. Passed by
// pointer: a copy would still read held afterwards.
struct mmu_user_held {
  struct mmu_directory *dir;
  bool write;
};
// Drops the placement ranges, so the next image's mappings land elsewhere.
void mmu_reset_user_ranges(struct mmu_directory *dir);

void *ksbrk(size_t length, struct object *alloc);
void *ksbrk_physical(size_t length, paddr_t *physical, struct object *alloc);
int mmu_init(paddr_t multiboot_header);
paddr_t mmu_kernel_virtual_to_physical(void *address, bool *exists);
void *mmu_map_frames(paddr_t src, size_t length, u64 flags);
// One page per entry of `frames`, which need not be contiguous. NULL when a
// page table could not be allocated; the frames stay the caller's.
void *mmu_map_frame_array(const paddr_t *frames, u64 count, u64 flags);
void *mmu_map_frame_array_to_region(const paddr_t *frames, u64 count,
                                    void *virtual, u64 flags);
WARN_UNUSED bool mmu_zero_frames(const paddr_t *frames, u64 count);
void mmu_update_stack(void (*function)(void));
// The BSP's boot stack top, which becomes pid 0's kernel stack. An AP
// has no equivalent: it stays on the ap_stacks[] entry (smp.c) its
// trampoline gave it until its first task_switch().
vaddr_t mmu_bsp_boot_stack_top(void);
// Forces `batches` worth of the page-table-metadata pool's growth now,
// which has to happen in isolation - see mmu.c's pt_meta_grow(). Called
// once from mmu_init(), not for general use.
void mmu_pt_meta_prewarm(int batches);
// An address space with the kernel half and an empty user half.
struct mmu_directory *mmu_directory_create(struct object *alloc);
// Between these the active directory's user half holds still, and `child`
// receives it a range at a time.
WARN_UNUSED struct mmu_user_held mmu_fork_begin(struct mmu_directory *child);
void mmu_fork_end(struct mmu_user_held *parent);
enum mmu_fork_mode {
  // The child's own pages: shared until either side writes, then copied.
  MMU_FORK_COW,
  // An object's frames, the same ones in both.
  MMU_FORK_ALIAS,
};
// False when a table or a frame could not be had.
WARN_UNUSED bool mmu_fork_range(const struct mmu_user_held *parent,
                                struct mmu_directory *child, void *start,
                                u64 length, enum mmu_fork_mode mode,
                                struct object *alloc);
// Frees `child`, which never ran, with whatever the ranges so far gave it.
void mmu_fork_abort(struct mmu_directory *child);
// `dir`'s user half is empty: its process unmapped everything as it exited.
void mmu_free_directory(struct mmu_directory *dir);
struct mmu_directory *mmu_get_active_directory(void);
void mmu_set_directory(struct mmu_directory *directory);
u64 mmu_unmap_frames(void *src, u64 length, bool free_frames);
// Frames a user unmap has cleared, held until the flush that covers them.
// A batch fills across calls and settles itself when full.
struct mmu_unmap_batch {
  paddr_t *frames;
  u64 count;
  u64 capacity;
  bool cleared;
};
// Leaves the flush and the frees to mmu_unmap_settle(). Only with no other
// thread in the address space, and settled before the next copy to or from
// user memory and before returning to the user.
u64 mmu_unmap_frames_batched(void *src, u64 length, bool free_frames,
                             struct mmu_unmap_batch *batch);
void mmu_unmap_settle(struct mmu_unmap_batch *batch);
// Whether `page` is mapped, a guard, or still held back after an unmap.
bool mmu_page_claimed(void *page);
// Whether `page` is held back after an unmap: an access to it is a use after
// free.
bool mmu_page_is_stale(void *page);
void mmu_remove_identity(void);
void mmu_init_new_core(void);
bool mmu_allocate_region(void *address, size_t length, u64 flags,
                         struct object *alloc);
void mmu_lazy_set_directory(struct mmu_directory *directory);
// Whether every page of the range is mapped for the user right now. Says
// nothing about a moment later: the kernel reads and writes user memory
// only through copyin()/copyout() (ubuf.h).
bool mmu_user_range_mapped(const void *ptr, u64 length);
// Backs the lazily-mapped pages of a user range for writing;
// ERROR_INVALID_USER_MEMORY if any page is not mapped writable for the user.
WARN_UNUSED err_t mmu_commit_user_range(const void *ptr, u64 length);
bool mmu_is_user_range(const void *ptr, u64 length);
// For a ring-3 fault. True if the PTE already allows the access: a sibling
// thread granted it and this core had the old translation. Flushes that page.
bool mmu_fault_was_stale_permission(void *address, u64 error_code);
// Sets or clears RW on the backed user pages of the range, under
// mappings_lock. A cleared one is flushed on every core before this returns.
void mmu_set_user_writable(void *start, u64 length, bool writable);
// The read side of dir->user_lock. Not recursive.
WARN_UNUSED struct mmu_user_held mmu_user_read_lock(struct mmu_directory *dir);
void mmu_user_read_unlock(struct mmu_user_held *held);
// Mapped for the user in held->dir, and if `write`, backed and writable with
// this core's translation refreshed: the write that follows cannot fault.
bool mmu_user_page_usable(const struct mmu_user_held *held, const void *address,
                          bool write);
bool mmu_kernel_pointer_mapped(const void *ptr, size_t length);
WARN_UNUSED err_t mmu_setup_user_random_region(void *address, size_t length,
                                               bool allocate, u64 flags,
                                               struct object *alloc,
                                               void **out);
WARN_UNUSED err_t mmu_setup_user_fixed_region(void *address, size_t length,
                                              bool allocate, u64 flags,
                                              struct object *alloc);
void *mmu_map_frames_to_region(paddr_t src, size_t length, void *virtual,
                               u64 flags);
// Backs an unbacked user page, or gives a shared one its own frame. For a
// ring-3 fault, or a range ring 0 is about to write: never for a ring-0
// fault.
bool mmu_check_fake_allocation(void *address, bool allocate);
void *mmu_alloc_kernel_with_guardpage(size_t length, struct object *alloc);
// Picks `length` of kernel address space at random, aligned to
// `alignment`, and takes it out of circulation so nothing else is handed
// it, for a caller that subdivides the range itself (see kheap.c). The
// pages stay unmapped until that caller maps them, which it does through
// mmu_allocate_region() - a path that does not consult
// mmu_is_region_free(), so a reservation blocks everyone but its owner.
WARN_UNUSED void *mmu_reserve_random_virtual(size_t length, size_t alignment);

size_t mmu_get_kernel_guardpage_allocation_size(void *ptr);

struct mmu_guardpage_info {
  // The region the guard page brackets, page-granular: the caller's own
  // allocation can start further in, since the front is padded so its
  // last byte butts against the trailing guard.
  void *start;
  size_t size;
  // Bytes outside the region the faulting address lies, counting the
  // first byte outside it as 1.
  u64 distance;
  // Which side of the region this guard page is on.
  bool trailing;
};

// Whether `address` lands in a guard page, and what it brackets. `out` is
// only written when this returns true, and `out->start` is NULL if the
// region itself could not be identified.
bool mmu_guardpage_lookup(void *address, struct mmu_guardpage_info *out);
void mmu_free_kernel_guardpage_allocation(void *ptr);
paddr_t mmu_dma_alloc(size_t size, struct object *alloc);
void mmu_dma_free(paddr_t physical, size_t size);
struct mmu_user_frame_counts {
  u64 private_frames;
  u64 shared_frames;
  u64 virtual_pages;
};
// User pages only, split the way struct usage_process reports them.
void mmu_count_user_frames(struct mmu_directory *dir,
                           struct mmu_user_frame_counts *out);
// Bytes of frames the page-table pool holds now, free slots included.
u64 mmu_pt_meta_held_bytes(void);
#endif // MMU_H
