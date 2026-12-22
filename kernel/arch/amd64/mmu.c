// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <arch/amd64/cpu.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/tlb.h>
#include <csprng.h>
#include <error.h>
#include <frame.h>
#include <mmu.h>
#include <multiboot2.h>
#include <panic.h>
#include <rwlock.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sv.h>
#include <sys/mman.h>

void flush_tlb(void);

// Passed by pointer: a copy would still read live after the release.
struct mmu_heap_held {
  bool live;
};

static struct mmu_heap_held mmu_heap_lock_acquire(void);
static void mmu_heap_lock_release(struct mmu_heap_held *heap);

// Backs every unbacked MMU_FLAG_FAKE_ALLOCATION page in every address space,
// so it stays zero: never writable, never freed, never shared.
static paddr_t fake_allocation_frame;

static inline bool is_fake_allocation_frame(paddr_t frame) {
  return fake_allocation_frame == frame;
}

static void assert_not_writable_fake(u64 pte) {
  sa_assert_check(!((pte & MMU_FLAG_PRESENT) && (pte & MMU_FLAG_RW) &&
                    is_fake_allocation_frame(pte & ~(u64)0xFFF)));
}

struct PT {
  u64 page[512];
};

struct PDT {
  u64 physical[512];
  struct PT *pt[512];
};

struct PDPT {
  u64 physical[512];
  struct PDT *pdt[512];
};

struct PML4T {
  u64 physical[512];
  struct PDPT *pdpt[512];
};

// The CPU walks the first page of each table as 512 8-byte entries
_Static_assert(sizeof(((struct PT *)0)->page) == PAGE_SIZE, "PT is hardware");
_Static_assert(offsetof(struct PDT, physical) == 0 &&
                   sizeof(((struct PDT *)0)->physical) == PAGE_SIZE,
               "PDT is hardware");
_Static_assert(offsetof(struct PDPT, physical) == 0 &&
                   sizeof(((struct PDPT *)0)->physical) == PAGE_SIZE,
               "PDPT is hardware");
_Static_assert(offsetof(struct PML4T, physical) == 0 &&
                   sizeof(((struct PML4T *)0)->physical) == PAGE_SIZE,
               "PML4T is hardware");

#define MMU_PAGE_RANGE 0x1000
#define MMU_PT_RANGE ((u64)(MMU_PAGE_RANGE) * 512)
#define MMU_PDT_RANGE ((u64)(MMU_PT_RANGE) * 512)
#define MMU_PDPT_RANGE ((u64)(MMU_PDT_RANGE) * 512)

static void pte_write(volatile u64 *pte, u64 value);
static u16 *pt_live_slot(const volatile void *entry);
static inline bool pte_claimed(u64 entry);
static bool map_page(const struct mmu_heap_held *heap, void *address,
                     u64 entry);
static bool user_map_page(const struct mmu_user_held *writer, void *address,
                          u64 entry, struct object *payer);
// `pt` stays in place from pt_ensure() until pt_release_hold() clears it.
struct pt_held {
  struct PT *pt;
  vaddr_t address;
};
static WARN_UNUSED bool pt_ensure(const struct mmu_heap_held *heap,
                                  struct mmu_directory *dir, vaddr_t address,
                                  struct pt_held *out);
static void pt_release_hold(const struct mmu_heap_held *heap,
                            struct pt_held *held);

// The addresses of the holds, innermost last. Under mmu_heap_lock. Kernel-half
// only: user-half tables change under their directory's write lock instead.
#define PT_HOLDS 4
static vaddr_t pt_holds[PT_HOLDS];
static u32 pt_hold_count;

// Whether a held address lies in the `range`-sized span around `address`.
static bool pt_held_within(vaddr_t address, u64 range) {
  for (u32 i = 0; i < pt_hold_count; i++) {
    if (0 == ((pt_holds[i] ^ address) & ~(range - 1))) {
      return true;
    }
  }
  return false;
}

static inline u64 pt_index(vaddr_t address) {
  return (address >> 12) & 0x1FF;
}

// The table holding `address`'s entry in `dir`, or NULL. `next` is the first
// address past the level found missing, or past the page when none is. A
// table being published or released reads as missing.
static struct PT *pt_lookup(struct mmu_directory *dir, vaddr_t address,
                            void **next) {
  struct PML4T *pml4t = dir->pml4t;
  u64 pml4t_index = (address >> 39) & 0x1FF;
  if (!(pml4t->physical[pml4t_index] & MMU_FLAG_PRESENT)) {
    ASSIGN_PTR(next, align_next_ptr(address, MMU_PDPT_RANGE));
    return NULL;
  }
  struct PDPT *pdpt = ((struct PDPT *const volatile *)pml4t->pdpt)[pml4t_index];
  u64 pdpt_index = (address >> 30) & 0x1FF;
  if (!pdpt || !(pdpt->physical[pdpt_index] & MMU_FLAG_PRESENT)) {
    ASSIGN_PTR(next, align_next_ptr(address, MMU_PDT_RANGE));
    return NULL;
  }
  struct PDT *pdt = ((struct PDT *const volatile *)pdpt->pdt)[pdpt_index];
  u64 pdt_index = (address >> 21) & 0x1FF;
  if (!pdt || !(pdt->physical[pdt_index] & MMU_FLAG_PRESENT)) {
    ASSIGN_PTR(next, align_next_ptr(address, MMU_PT_RANGE));
    return NULL;
  }
  ASSIGN_PTR(next, align_next_ptr(address, MMU_PAGE_RANGE));
  return ((struct PT *const volatile *)pdt->pt)[pdt_index];
}

static bool table_is_empty(const u64 *entries) {
  for (int i = 0; i < 512; i++) {
    if (entries[i] & MMU_FLAG_PRESENT) {
      return false;
    }
  }
  return true;
}

static u64 *get_page(const struct mmu_heap_held *heap, void *src, void **next) {
  sa_assert_check(heap->live);
  sa_assert_check(!mmu_is_user_range(src, 1));
  struct PT *pt = pt_lookup(mmu_get_active_directory(), (vaddr_t)src, next);
  return pt ? &pt->page[pt_index((vaddr_t)src)] : NULL;
}

extern struct PML4T PML4T;

extern void *_kernel_end;

// First address of the canonical hole: one bound rejects non-canonical and
// kernel addresses at once.
#define MMU_USER_SPACE_LIMIT ((vaddr_t)0x0000800000000000ULL)
// First address past the canonical hole.
#define MMU_KERNEL_SPACE_BASE ((vaddr_t)0xFFFF800000000000ULL)

// Raw PTE value for `address` in the calling task's active address space,
// or 0 (every flag clear, PRESENT included) if some level of the walk
// above it is absent.
// mmu_heap_lock keeps a released table's slot mapped while a user-half
// table changes under the walk.
static u64 mmu_lookup_pte(void *address) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  struct PT *pt = pt_lookup(mmu_get_active_directory(), (vaddr_t)address, NULL);
  u64 pte = pt ? ((volatile u64 *)pt->page)[pt_index((vaddr_t)address)] : 0;
  mmu_heap_lock_release(&heap);
  return pte;
}

static u64 mmu_lookup_user_pte(const struct mmu_user_held *held,
                               const void *address) {
  sa_assert_check(held->dir);
  struct PT *pt = pt_lookup(held->dir, (vaddr_t)address, NULL);
  if (!pt) {
    return 0;
  }
  return ((volatile u64 *)pt->page)[pt_index((vaddr_t)address)];
}

// A write this resolves rather than refuses: an unbacked page gets a frame,
// a backed private one without RW gets its own copy.
static bool user_write_resolvable(u64 pte) {
  if (!(pte & MMU_FLAG_PRESENT)) {
    return false;
  }
  if (is_fake_allocation_frame(pte & ~(u64)0xFFF)) {
    return 0 != (pte & MMU_FLAG_FAKE_ALLOCATION);
  }
  return (pte & MMU_FLAG_USER) && !(pte & (MMU_FLAG_RW | MMU_FLAG_SHARED));
}

// Whether [ptr, ptr+length) lies entirely below the canonical hole; says
// nothing about whether it is mapped.
bool mmu_is_user_range(const void *ptr, u64 length) {
  if (0 == length) {
    return true;
  }
  vaddr_t end;
  if (__builtin_add_overflow((vaddr_t)ptr, (vaddr_t)length, &end)) {
    return false;
  }
  return end <= MMU_USER_SPACE_LIMIT;
}

// Whether every page of [ptr, ptr+length) is mapped for the user in the
// calling task's address space and, if `write`, backed and writable. A write
// backs a lazily-backed page, or copies a shared one, here, where a refusal
// is still an error the syscall can return rather than a ring-0 fault.
static bool mmu_user_range_accessible(const void *ptr, u64 length, bool write) {
  if (!mmu_is_user_range(ptr, length)) {
    return false;
  }
  if (0 == length) {
    return true;
  }

  vaddr_t start = (vaddr_t)ptr;
  vaddr_t end = start + (vaddr_t)length;

  struct mmu_directory *dir = mmu_get_active_directory();
  vaddr_t page = start & ~((vaddr_t)PAGE_SIZE - 1);
  for (; page < end; page += PAGE_SIZE) {
    struct mmu_user_held held = mmu_user_read_lock(dir);
    u64 pte = mmu_lookup_user_pte(&held, (void *)page);
    mmu_user_read_unlock(&held);
    if (!(pte & MMU_FLAG_PRESENT) || !(pte & MMU_FLAG_USER)) {
      return false;
    }
    if (!write) {
      continue;
    }
    if (user_write_resolvable(pte)) {
      // Refused for a mapping without PROT_WRITE, or a sibling resolved it
      // first; either way the PTE read below is the answer.
      (void)mmu_check_fake_allocation((void *)page);
      held = mmu_user_read_lock(dir);
      pte = mmu_lookup_user_pte(&held, (void *)page);
      mmu_user_read_unlock(&held);
    }
    if (!(pte & MMU_FLAG_RW)) {
      return false;
    }
  }
  return true;
}

// A page-table lookup, not an access, so it is safe on a pointer the kernel
// does not trust.
bool mmu_kernel_pointer_mapped(const void *ptr, size_t length) {
  if (0 == length) {
    return true;
  }

  vaddr_t start = (vaddr_t)ptr;
  vaddr_t end;
  if (__builtin_add_overflow(start, (vaddr_t)length, &end)) {
    return false;
  }
  // pt_lookup() reads only bits 47:12, so a non-canonical address finds the
  // entry of a canonical one, and the access it vouches for is a #GP.
  if (end > MMU_USER_SPACE_LIMIT && start < MMU_KERNEL_SPACE_BASE) {
    return false;
  }

  vaddr_t page = start & ~((vaddr_t)PAGE_SIZE - 1);
  for (; page < end; page += PAGE_SIZE) {
    if (!(mmu_lookup_pte((void *)page) & MMU_FLAG_PRESENT)) {
      return false;
    }
  }
  return true;
}

bool mmu_user_range_mapped(const void *ptr, u64 length) {
  return mmu_user_range_accessible(ptr, length, false);
}

WARN_UNUSED err_t mmu_commit_user_range(const void *ptr, u64 length) {
  if (!mmu_user_range_accessible(ptr, length, true)) {
    return ERROR_INVALID_USER_MEMORY;
  }
  return ERROR_SUCCESS;
}

static struct mmu_directory orig_active_directory;

// Guards every walk or change of the kernel-half page tables, and heap_end and
// pt_meta: pt_ensure() publishes a table with two non-atomic writes.
// Reentrant on one core: safe_allocation -> pt_meta_grow -> safe_allocation.
static lock_t mmu_heap_lock;
static volatile int mmu_heap_lock_owner = -1;
static volatile int mmu_heap_lock_depth = 0;
// irq_handler() takes this lock with IF=0, so a release must not sti unless
// the outermost acquire found interrupts enabled.
static volatile bool mmu_heap_lock_restore_if = false;

static inline bool flags_interrupts_enabled(void) {
  u64 flags;
  __asm__ volatile("pushfq\n\tpop %0" : "=r"(flags));
  return 0 != (flags & (1ull << 9));
}

// Interrupts masked before the owner check: a handler between lock_acquire()
// and the owner write would spin on the lock this core holds.
static struct mmu_heap_held mmu_heap_lock_acquire(void) {
  bool was_enabled = flags_interrupts_enabled();
  interrupts_disable();
  int me = core_id_get();
  if (mmu_heap_lock_owner == me) {
    mmu_heap_lock_depth++;
    return (struct mmu_heap_held){.live = true};
  }
  lock_acquire(&mmu_heap_lock);
  mmu_heap_lock_owner = me;
  mmu_heap_lock_depth = 1;
  mmu_heap_lock_restore_if = was_enabled;
  return (struct mmu_heap_held){.live = true};
}

static void mmu_heap_lock_release(struct mmu_heap_held *heap) {
  sa_assert_check(heap->live);
  heap->live = false;
  mmu_heap_lock_depth--;
  if (0 == mmu_heap_lock_depth) {
    sa_assert_check(0 == pt_hold_count);
    bool restore_if = mmu_heap_lock_restore_if;
    mmu_heap_lock_owner = -1;
    lock_release(&mmu_heap_lock);
    if (restore_if) {
      interrupts_enable();
    }
  }
}

struct mmu_user_held mmu_user_read_lock(struct mmu_directory *dir) {
  struct task *me = get_current_task();
  if (me && !me->process->ever_multithreaded && dir == me->process->directory) {
    return (struct mmu_user_held){.dir = dir, .write = false, .locked = false};
  }
  rwlock_read_acquire(&dir->user_lock);
  return (struct mmu_user_held){.dir = dir, .write = false, .locked = true};
}

void mmu_user_read_unlock(struct mmu_user_held *held) {
  sa_assert_check(held->dir && !held->write);
  if (held->locked) {
    rwlock_read_release(&held->dir->user_lock);
  }
  held->dir = NULL;
}

// Recursive for the task holding it: a region setup unmaps what it made when
// it fails part way.
static struct mmu_user_held user_write_lock(void) {
  struct mmu_directory *dir = mmu_get_active_directory();
  struct task *me = get_current_task();
  sa_assert_check(me);
  struct mmu_user_held held = {.dir = dir, .write = true};
  if (dir->user_writer == me) {
    dir->user_write_depth++;
    return held;
  }
  // A copy holding the read side can be waiting for mmu_heap_lock.
  sa_assert_check(mmu_heap_lock_owner != core_id_get());
  rwlock_write_acquire(&dir->user_lock);
  dir->user_writer = me;
  dir->user_write_depth = 1;
  return held;
}

static void user_write_unlock(struct mmu_user_held *held) {
  sa_assert_check(held->dir && held->write);
  struct mmu_directory *dir = held->dir;
  held->dir = NULL;
  if (0 != --dir->user_write_depth) {
    return;
  }
  dir->user_writer = NULL;
  rwlock_write_release(&dir->user_lock);
}

// `out` is held only when this returns true.
static bool user_write_lock_range(const void *address, u64 length,
                                  struct mmu_user_held *out) {
  *out = (struct mmu_user_held){0};
  if (0 == length || !mmu_is_user_range(address, length)) {
    return false;
  }
  *out = user_write_lock();
  return true;
}

// Kernel-half pages that were unmapped, oldest first. Another core may still
// have the translation cached, so the address keeps its STALE entry until
// tlb_retired_everywhere(tag).
#define QUARANTINE_CAP 4096
#define QUARANTINE_DRAIN_BATCH 256
struct quarantined {
  vaddr_t page;
  u32 tag;
};
static lock_t quarantine_lock;
static struct quarantined quarantine[QUARANTINE_CAP];
static u64 quarantine_head;
static u64 quarantine_count;

static void quarantine_drain(const struct mmu_heap_held *heap, u64 limit);
static void maybe_free_empty_tables(const struct mmu_heap_held *heap,
                                    void *address);
static bool guard_window_cursor_table(const struct mmu_heap_held *heap,
                                      vaddr_t address);
static bool in_temp_region(vaddr_t address);

// Another core can queue an entry after this one last flushed.
static bool quarantine_retired(const struct quarantined *q) {
  return tlb_flushed_here(q->tag) && tlb_retired_everywhere(q->tag);
}

// `page` must already read STALE: the tag has to postdate the PTE write.
static void quarantine_add(const struct mmu_heap_held *heap, void *page) {
  lock_acquire(&quarantine_lock);
  if (QUARANTINE_CAP == quarantine_count) {
    lock_release(&quarantine_lock);
    // No core translates `page`, or anything queued, once this returns.
    tlb_flush_everywhere();
    quarantine_drain(heap, QUARANTINE_CAP);
    pte_write(get_page(heap, page, NULL), 0);
    maybe_free_empty_tables(heap, page);
    return;
  }
  struct quarantined *q =
      &quarantine[(quarantine_head + quarantine_count) % QUARANTINE_CAP];
  q->page = (vaddr_t)page;
  q->tag = tlb_retire();
  quarantine_count++;
  lock_release(&quarantine_lock);
}

static void allocate_next_pt(const struct mmu_heap_held *heap, void *address);
static bool virtual_to_physical(const struct mmu_heap_held *heap, void *address,
                                paddr_t *out);

static void *heap_end;

// Address space a subsystem subdivides itself. Its pages read free in the
// page tables until carved, so only this keeps them from other callers.
#define MMU_MAX_VA_RESERVATIONS 32
static struct {
  vaddr_t base;
  vaddr_t end;
} va_reservations[MMU_MAX_VA_RESERVATIONS];
static u64 va_reservation_count = 0;

static bool va_is_reserved(const struct mmu_heap_held *heap, vaddr_t base,
                           vaddr_t end) {
  sa_assert_check(heap->live);
  for (u64 i = 0; i < va_reservation_count; i++) {
    if (base < va_reservations[i].end && va_reservations[i].base < end) {
      return true;
    }
  }
  return false;
}

static bool va_reserve(const struct mmu_heap_held *heap, vaddr_t base,
                       size_t length) {
  sa_assert_check(heap->live);
  if (va_reservation_count >= MMU_MAX_VA_RESERVATIONS) {
    return false;
  }
  va_reservations[va_reservation_count].base = base;
  va_reservations[va_reservation_count].end = base + length;
  va_reservation_count++;
  return true;
}

static bool mmu_is_region_free(const struct mmu_heap_held *heap, void *address,
                               size_t length);

// A free kernel-half range at random.
static bool place_random_kernel_region(const struct mmu_heap_held *heap,
                                       size_t length, vaddr_t *out) {
  if (0 == length) {
    return false;
  }
  for (int attempt = 0; attempt < 64; attempt++) {
    vaddr_t candidate =
        csprng_core_get_uniform(0xffffffffffffffff - KERNEL_VIRTUAL_BASE) +
        KERNEL_VIRTUAL_BASE;
    sa_assert_check(candidate >= KERNEL_VIRTUAL_BASE);
    candidate &= ~(u64)0xFFF;
    if (mmu_is_region_free(heap, (void *)candidate, length)) {
      *out = candidate;
      return true;
    }
  }
  return false;
}

void *mmu_reserve_random_virtual(size_t length, size_t alignment) {
  // One hold across both: the placement only finds the range free, and
  // nothing else may be handed it before the reservation lands.
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  vaddr_t base;
  if (!place_random_kernel_region(&heap, length + alignment, &base)) {
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  vaddr_t aligned = align_up_int(base, alignment);
  if (!va_reserve(&heap, aligned, length)) {
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  mmu_heap_lock_release(&heap);
  return (void *)aligned;
}

// Proof that the tables a walk reads hold still: mmu_heap_lock for the kernel
// half, the directory's user lock for the user half.
struct mmu_walk {
  struct mmu_directory *dir;
};

static struct mmu_walk heap_walk(const struct mmu_heap_held *heap) {
  sa_assert_check(heap->live);
  return (struct mmu_walk){.dir = mmu_get_active_directory()};
}

static struct mmu_walk user_walk(const struct mmu_user_held *held) {
  sa_assert_check(held->dir);
  return (struct mmu_walk){.dir = held->dir};
}

static u64 *walk_page(const struct mmu_walk *walk, vaddr_t address,
                      void **next) {
  struct PT *pt = pt_lookup(walk->dir, address, next);
  return pt ? &pt->page[pt_index(address)] : NULL;
}

// The first claimed page in [p, end), or `end` if none; blind to
// reservations.
static vaddr_t first_claimed_page(const struct mmu_walk *walk, vaddr_t p,
                                  vaddr_t end) {
  // A level that is not present frees everything under it, so the walk
  // steps over it whole rather than page by page.
  while (p < end) {
    void *next;
    u64 *pte = walk_page(walk, p, &next);
    if (pte && pte_claimed(*pte)) {
      return p;
    }
    if ((vaddr_t)next <= p) {
      break; // stepped past the top of the address space
    }
    p = (vaddr_t)next;
  }
  return end;
}

static bool mmu_is_region_free(const struct mmu_heap_held *heap, void *address,
                               size_t length) {
  // Before the per-page walk: a reservation's pages are deliberately
  // unmapped, so the walk alone would call them free.
  vaddr_t p = (vaddr_t)address;
  vaddr_t end = p + length;
  if (end < p) {
    return false;
  }
  if (va_is_reserved(heap, p, end)) {
    return false;
  }
  struct mmu_walk walk = heap_walk(heap);
  return end == first_claimed_page(&walk, p, end);
}

// No reservation lies in the user half.
static bool user_region_free(const struct mmu_user_held *writer, void *address,
                             size_t length) {
  vaddr_t p = (vaddr_t)address;
  vaddr_t end = p + length;
  if (end < p) {
    return false;
  }
  struct mmu_walk walk = user_walk(writer);
  return end == first_claimed_page(&walk, p, end);
}

#define USER_RANGE_PROBES 8
// So a nearly full range is not rescanned after every unmap from it.
#define USER_RANGE_REOPEN_PAGES (MMU_USER_RANGE_SIZE / 16 / PAGE_SIZE)

void mmu_reset_user_ranges(struct mmu_directory *dir) {
  rwlock_write_acquire(&dir->user_lock);
  memset(&dir->ranges, 0, sizeof(dir->ranges));
  rwlock_write_release(&dir->user_lock);
}

static void user_ranges_note_unmap(const struct mmu_user_held *writer,
                                   vaddr_t start, vaddr_t end) {
  sa_assert_check(writer->dir && writer->write);
  struct mmu_user_ranges *r = &writer->dir->ranges;
  for (int i = 0; i < MMU_USER_RANGES; i++) {
    vaddr_t lo = r->base[i];
    vaddr_t hi = lo + MMU_USER_RANGE_SIZE;
    if (!lo || !(r->full & (1u << i)) || end <= lo || hi <= start) {
      continue;
    }
    lo = start > lo ? start : lo;
    hi = end < hi ? end : hi;
    r->freed[i] += (u32)((hi - lo) / PAGE_SIZE);
    if (r->freed[i] >= USER_RANGE_REOPEN_PAGES) {
      r->full &= ~(1u << i);
    }
  }
}

// One of the open ranges at random, opening a new one when none is; false
// when every slot holds a full range.
static bool user_range_pick(const struct mmu_user_held *writer,
                            struct mmu_user_ranges *r, int *out) {
  sa_assert_check(writer->dir && writer->write);
  int open[MMU_USER_RANGES];
  int n = 0;
  int unused = -1;
  for (int i = 0; i < MMU_USER_RANGES; i++) {
    if (0 == r->base[i]) {
      if (-1 == unused) {
        unused = i;
      }
    } else if (!(r->full & (1u << i))) {
      open[n++] = i;
    }
  }
  if (n > 0) {
    *out = open[csprng_core_get_uniform((u64)n - 1)];
    return true;
  }
  if (-1 == unused) {
    return false;
  }
  for (;;) {
    vaddr_t base = (1 + csprng_core_get_uniform(
                            MMU_USER_MAP_LIMIT / MMU_USER_RANGE_SIZE - 2)) *
                   MMU_USER_RANGE_SIZE;
    bool taken = false;
    for (int i = 0; i < MMU_USER_RANGES; i++) {
      taken |= (r->base[i] == base);
    }
    if (!taken) {
      r->base[unused] = base;
      *out = unused;
      return true;
    }
  }
}

// The first page in [p, end) that is not claimed, or `end`.
static vaddr_t first_unclaimed_page(const struct mmu_walk *walk, vaddr_t p,
                                    vaddr_t end) {
  while (p < end) {
    void *next;
    u64 *pte = walk_page(walk, p, &next);
    if (!pte || !pte_claimed(*pte)) {
      return p;
    }
    p += PAGE_SIZE;
  }
  return end;
}

// The lowest free spot for `length` bytes, page-aligned, starting in
// [from, end - length].
static bool first_fit(const struct mmu_walk *walk, vaddr_t from, vaddr_t end,
                      vaddr_t length, vaddr_t *out) {
  vaddr_t p = from;
  while (p + length <= end) {
    vaddr_t claimed = first_claimed_page(walk, p, p + length);
    if (claimed == p + length) {
      *out = p;
      return true;
    }
    p = first_unclaimed_page(walk, claimed, end);
  }
  return false;
}

// A free spot for `length` in one of the directory's ranges.
static bool user_range_place(const struct mmu_user_held *writer, size_t length,
                             vaddr_t *out) {
  if (length > MMU_USER_RANGE_SIZE / 4) {
    return false;
  }
  struct mmu_user_ranges *r = &writer->dir->ranges;
  struct mmu_walk walk = user_walk(writer);
  vaddr_t aligned = align_up_int(length, PAGE_SIZE);
  u64 last_spot = (MMU_USER_RANGE_SIZE - aligned) / PAGE_SIZE;
  int slot;
  while (user_range_pick(writer, r, &slot)) {
    vaddr_t base = r->base[slot];
    vaddr_t from = 0;
    for (int i = 0; i < USER_RANGE_PROBES; i++) {
      from = base + csprng_core_get_uniform(last_spot) * PAGE_SIZE;
      if (user_region_free(writer, (void *)from, length)) {
        *out = from;
        return true;
      }
    }
    vaddr_t fit;
    bool found =
        first_fit(&walk, from, base + MMU_USER_RANGE_SIZE, aligned, &fit);
    if (!found) {
      found = first_fit(&walk, base, from + aligned, aligned, &fit);
    }
    if (found) {
      if (user_region_free(writer, (void *)fit, length)) {
        *out = fit;
        return true;
      }
    }
    r->full |= 1u << slot;
    r->freed[slot] = 0;
  }
  return false;
}

static void *mmu_find_free_virtual_region(const struct mmu_heap_held *heap,
                                          size_t length) {
  sa_assert_check(heap->live);
  for (size_t offset = 0;; offset += PAGE_SIZE) {
    if (mmu_is_region_free(heap, (void *)((vaddr_t)heap_end + offset),
                           length)) {
      void *r = (void *)((vaddr_t)heap_end + offset);
      // Only a one-page search moves heap_end: it skips no free page.
      if (PAGE_SIZE == length) {
        heap_end = (void *)((vaddr_t)heap_end + offset + length);
      }
      return r;
    }
  }
}

static u64 map_frames_entry(u64 i, const paddr_t *frames, paddr_t run,
                            u64 flags) {
  paddr_t frame = frames ? frames[i] : run + i * PAGE_SIZE;
  return (frame & ~(u64)0xFFF) | flags | MMU_FLAG_PRESENT;
}

static bool map_user_frames(const struct mmu_user_held *writer, void *virtual,
                            u64 count, const paddr_t *frames, paddr_t run,
                            u64 flags, struct object *payer) {
  for (u64 i = 0; i < count; i++) {
    void *page = (void *)((vaddr_t)virtual + i * PAGE_SIZE);
    if (!user_map_page(writer, page, map_frames_entry(i, frames, run, flags),
                       payer)) {
      mmu_unmap_frames(virtual, i * PAGE_SIZE, false);
      return false;
    }
  }
  return true;
}

static bool map_kernel_frames(const struct mmu_heap_held *heap, void *virtual,
                              u64 count, const paddr_t *frames, paddr_t run,
                              u64 flags) {
  for (u64 i = 0; i < count; i++) {
    void *page = (void *)((vaddr_t)virtual + i * PAGE_SIZE);
    if (!map_page(heap, page, map_frames_entry(i, frames, run, flags))) {
      mmu_unmap_frames(virtual, i * PAGE_SIZE, false);
      return false;
    }
  }
  return true;
}

// Maps `count` pages at `virtual`: frames[i], or the run from `run` when
// `frames` is NULL. False when a page table could not be allocated. The
// frames belong to the caller, so the unwind unmaps without freeing. A user
// page's tables are charged to `payer`; the kernel half's are the kernel's.
static bool map_frames(void *virtual, u64 count, const paddr_t *frames,
                       paddr_t run, u64 flags, struct object *payer) {
  struct mmu_user_held writer;
  if (user_write_lock_range(virtual, count * PAGE_SIZE, &writer)) {
    bool ok =
        map_user_frames(&writer, virtual, count, frames, run, flags, payer);
    user_write_unlock(&writer);
    return ok;
  }
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  bool ok = map_kernel_frames(&heap, virtual, count, frames, run, flags);
  mmu_heap_lock_release(&heap);
  return ok;
}

// `src` need not be page-aligned; `length` counts from the start of its page.
void *mmu_map_frames_to_region(paddr_t src, size_t length, void *virtual,
                               u64 flags, struct object *payer) {
  u64 count = align_up_int(length, PAGE_SIZE) / PAGE_SIZE;
  if (!map_frames(virtual, count, NULL, src, flags, payer)) {
    return NULL;
  }
  return (void *)((vaddr_t)virtual + (src & 0xFFF));
}

void *mmu_map_frames(paddr_t src, size_t length, u64 flags) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  void *virtual = mmu_find_free_virtual_region(&heap, length);
  void *r =
      mmu_map_frames_to_region(src, length, virtual, flags, &kernel_allocator);
  mmu_heap_lock_release(&heap);
  return r;
}

static void pt_meta_release(void *table, size_t size);
static void user_table_free(void *table, size_t size);

// `heap` is NULL for the user half, whose tables were charged.
static void table_free(const struct mmu_heap_held *heap, void *table,
                       size_t size) {
  if (heap) {
    pt_meta_release(table, size);
    return;
  }
  user_table_free(table, size);
}

// `heap` is NULL for the user half, which no hold, guard window or temp slot
// lies in.
static void free_empty_tables(const struct mmu_heap_held *heap,
                              struct mmu_directory *directory, void *address) {
  const int PDT_SHIFT = 12 + 9 * 1;
  const int PDPT_SHIFT = 12 + 9 * 2;
  const int PML4_SHIFT = 12 + 9 * 3;

  u64 pml4t_index = ((vaddr_t)address >> PML4_SHIFT) & 0x1FF;
  u64 pdpt_index = ((vaddr_t)address >> PDPT_SHIFT) & 0x1FF;
  u64 pdt_index = ((vaddr_t)address >> PDT_SHIFT) & 0x1FF;

  if (!(directory->pml4t->physical[pml4t_index] & MMU_FLAG_PRESENT)) {
    return;
  }
  struct PDPT *pdpt = directory->pml4t->pdpt[pml4t_index];
  if (!(pdpt->physical[pdpt_index] & MMU_FLAG_PRESENT)) {
    return;
  }
  struct PDT *pdt = pdpt->pdt[pdpt_index];
  if (!(pdt->physical[pdt_index] & MMU_FLAG_PRESENT)) {
    return;
  }
  struct PT *pt = pdt->pt[pdt_index];

  if (heap && guard_window_cursor_table(heap, (vaddr_t)address)) {
    return;
  }
  if (heap && pt_held_within((vaddr_t)address, MMU_PT_RANGE)) {
    return;
  }
  // temp_map() writes these tables without a lock.
  if (heap && in_temp_region((vaddr_t)address)) {
    return;
  }

  // One walk down, then unwind upward. Each level above the PT is only
  // examined because the one below it was actually freed.
  // Nearest first: a neighbour of the page just cleared is the likeliest
  // entry still claimed, and a scan from 0 costs O(index) every call.
  u64 index = ((vaddr_t)address >> 12) & 0x1FF;
  const u16 *live = pt_live_slot(pt);
  if (live) {
    if (0 != __atomic_load_n(live, __ATOMIC_RELAXED)) {
      return;
    }
  } else {
    for (u64 d = 0; d < 512; d++) {
      // A trailing guard can be the sole entry in a table, and its PTE is
      // the only thing claiming that address - releasing the table drops
      // it.
      if ((index + d < 512 && pte_claimed(pt->page[index + d])) ||
          (d <= index && pte_claimed(pt->page[index - d]))) {
        return;
      }
    }
  }
  // Must happen before the frames are freed - nothing may be able to
  // reach `pt` once its memory can be handed out again.
  pdt->physical[pdt_index] = 0;
  pdt->pt[pdt_index] = NULL;
  table_free(heap, pt, sizeof(*pt));

  // A held address has no PT of its own to keep these while pt_ensure() is
  // still allocating it.
  if (!table_is_empty(pdt->physical) ||
      (heap && pt_held_within((vaddr_t)address, MMU_PDT_RANGE))) {
    return;
  }
  pdpt->physical[pdpt_index] = 0;
  pdpt->pdt[pdpt_index] = NULL;
  table_free(heap, pdt, sizeof(*pdt));

  if (!table_is_empty(pdpt->physical) ||
      (heap && pt_held_within((vaddr_t)address, MMU_PDPT_RANGE))) {
    return;
  }
  // Index 511 is the kernel half, aliased by pointer into every directory
  // (mmu_directory_create()). Freeing that PDPT would zero this directory's
  // entry while every other one still pointed at the released memory.
  if (511 == pml4t_index) {
    return;
  }
  directory->pml4t->physical[pml4t_index] = 0;
  directory->pml4t->pdpt[pml4t_index] = NULL;
  table_free(heap, pdpt, sizeof(*pdpt));
}

static void maybe_free_empty_tables(const struct mmu_heap_held *heap,
                                    void *address) {
  sa_assert_check(heap->live);
  free_empty_tables(heap, mmu_get_active_directory(), address);
}

static void maybe_free_empty_user_tables(const struct mmu_user_held *writer,
                                         void *address) {
  sa_assert_check(writer->dir && writer->write);
  free_empty_tables(NULL, writer->dir, address);
}

// Frees the addresses of up to `limit` quarantined pages every core has
// flushed past.
static void quarantine_drain(const struct mmu_heap_held *heap, u64 limit) {
  sa_assert_check(heap->live);
  // This core must flush for what it has just queued even when it drains
  // nothing.
  tlb_quiesce();
  for (u64 i = 0; i < limit; i++) {
    lock_acquire(&quarantine_lock);
    // A page under a held table waits, so that the table it empties is
    // freed when it goes rather than left behind.
    if (0 == quarantine_count ||
        !quarantine_retired(&quarantine[quarantine_head]) ||
        pt_held_within(quarantine[quarantine_head].page, MMU_PDT_RANGE)) {
      lock_release(&quarantine_lock);
      break;
    }
    void *page = (void *)quarantine[quarantine_head].page;
    quarantine_head = (quarantine_head + 1) % QUARANTINE_CAP;
    quarantine_count--;
    lock_release(&quarantine_lock);

    u64 *pte = get_page(heap, page, NULL);
    if (pte && MMU_FLAG_STALE == *pte) {
      pte_write(pte, 0);
      maybe_free_empty_tables(heap, page);
    }
  }
}

bool mmu_page_claimed(void *page) {
  return pte_claimed(mmu_lookup_pte(page));
}

static void unmap_kernel(void *src, u64 length, bool free_frames) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  void *p = src;
  void *end = (void *)((vaddr_t)src + length);
  while (p < end) {
    void *this_page = p;
    u64 *pte = get_page(&heap, p, &p);
    if (!pte) {
      continue;
    }
    if (*pte & MMU_FLAG_PRESENT) {
      paddr_t frame = *pte & ~((u64)0xFFF);
      // The address stays claimed until no core can still translate it,
      // whether or not a frame goes with it.
      pte_write(pte, MMU_FLAG_STALE);
      quarantine_add(&heap, this_page);
      if (free_frames && !is_fake_allocation_frame(frame)) {
        frame_free(frame);
      }
    } else if (*pte & MMU_FLAG_GUARD) {
      pte_write(pte, 0);
      maybe_free_empty_tables(&heap, this_page);
    }
  }
  quarantine_drain(&heap, QUARANTINE_DRAIN_BATCH);
  mmu_heap_lock_release(&heap);
}

// Frames a user unmap holds until the shootdown that covers them returns.
#define UNMAP_BATCH 64

void mmu_unmap_settle(struct mmu_unmap_batch *batch) {
  flush_tlb();
  if (batch->cleared) {
    tlb_shootdown(mmu_get_active_directory());
  }
  for (u64 i = 0; i < batch->count; i++) {
    frame_free(batch->frames[i]);
  }
  batch->count = 0;
  batch->cleared = false;
}

u64 mmu_unmap_frames(void *src, u64 length, bool free_frames) {
  return mmu_unmap_frames_batched(src, length, free_frames, NULL);
}

// Returns how many USER pages it cleared, so a caller that expects to find
// nothing can say so when it does.
u64 mmu_unmap_frames_batched(void *src, u64 length, bool free_frames,
                             struct mmu_unmap_batch *batch) {
  if (!mmu_is_user_range(src, length)) {
    unmap_kernel(src, length, free_frames);
    return 0;
  }
  if (0 == length) {
    return 0;
  }
  paddr_t local_frames[UNMAP_BATCH];
  struct mmu_unmap_batch local = {local_frames, 0, UNMAP_BATCH, false};
  struct mmu_unmap_batch *b = batch ? batch : &local;
  struct mmu_user_held writer = user_write_lock();
  struct mmu_walk walk = user_walk(&writer);
  u64 user_pages = 0;
  void *p = src;
  void *end = (void *)((vaddr_t)src + length);
  user_ranges_note_unmap(&writer, (vaddr_t)src, (vaddr_t)end);
  while (p < end) {
    void *this_page = p;
    u64 *page = walk_page(&walk, (vaddr_t)p, &p);
    if (!page) {
      continue;
    }
    // An unbacked page is PRESENT with the fake allocation frame; a guard page
    // is not PRESENT.
    u16 flags = *page & 0xFFF;
    if (!(flags & (MMU_FLAG_PRESENT | MMU_FLAG_GUARD))) {
      continue;
    }
    paddr_t frame = *page & ~((u64)0xFFF);
    if (flags & MMU_FLAG_USER) {
      user_pages++;
    }
    b->cleared = true;
    pte_write(page, 0);
    if (free_frames && !is_fake_allocation_frame(frame)) {
      b->frames[b->count++] = frame;
    }
    // Not gated on free_frames - that concerns the caller's data
    // frames, not the PT's own.
    maybe_free_empty_user_tables(&writer, this_page);
    if (b->capacity == b->count) {
      mmu_unmap_settle(b);
    }
  }
  if (b == &local) {
    mmu_unmap_settle(b);
  }
  user_write_unlock(&writer);
  return user_pages;
}

// For a directory whose user half is empty: a process unmaps everything it
// has as it exits, and the tables go as they empty.
void mmu_free_directory(struct mmu_directory *dir) {
  user_table_free(dir->pml4t, sizeof(*dir->pml4t));
  kfree(dir);
}

void mmu_count_user_frames(struct mmu_directory *dir,
                           struct mmu_user_frame_counts *out) {
  out->private_frames = 0;
  out->shared_frames = 0;
  out->virtual_pages = 0;
  struct mmu_user_held held = mmu_user_read_lock(dir);
  for (int i = 0; i < 511; i++) {
    if (!(dir->pml4t->physical[i] & MMU_FLAG_PRESENT)) {
      continue;
    }
    struct PDPT *pdpt = dir->pml4t->pdpt[i];
    for (int j = 0; j < 512; j++) {
      if (!(pdpt->physical[j] & MMU_FLAG_PRESENT)) {
        continue;
      }
      struct PDT *pdt = pdpt->pdt[j];
      for (int k = 0; k < 512; k++) {
        if (!(pdt->physical[k] & MMU_FLAG_PRESENT)) {
          continue;
        }
        struct PT *pt = pdt->pt[k];
        for (int m = 0; m < 512; m++) {
          u64 entry = pt->page[m];
          if ((entry & (MMU_FLAG_PRESENT | MMU_FLAG_USER)) !=
              (MMU_FLAG_PRESENT | MMU_FLAG_USER)) {
            continue;
          }
          out->virtual_pages++;
          if (is_fake_allocation_frame(entry & ~(u64)0xFFF)) {
            continue;
          }
          if (entry & (MMU_FLAG_SHARED | MMU_FLAG_PCD)) {
            out->shared_frames++;
          } else {
            out->private_frames++;
          }
        }
      }
    }
  }
  mmu_user_read_unlock(&held);
}

// Claims `page` with no frame behind it.
static bool guardpage_claim(const struct mmu_heap_held *heap, void *page) {
  return map_page(heap, page, MMU_FLAG_GUARD);
}

void mmu_free_kernel_guardpage_allocation(void *ptr) {
  // `ptr` is padded into its first page so the data ends at the trailing guard.
  size_t s = mmu_get_kernel_guardpage_allocation_size(ptr);
  s += PAGE_SIZE * 2;
  vaddr_t p = (vaddr_t)ptr;
  p -= p % PAGE_SIZE;
  p -= PAGE_SIZE;
  mmu_unmap_frames((void *)p, s, true);
}

size_t mmu_get_kernel_guardpage_allocation_size(void *ptr) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  size_t s = 0;
  vaddr_t p = (vaddr_t)ptr;
  p -= p % PAGE_SIZE;
  for (;;) {
    volatile u64 *pg = get_page(&heap, (void *)p, NULL);
    sa_assert_check(pg);
    if (*pg & MMU_FLAG_GUARD) {
      break;
    }
    s += PAGE_SIZE;
    p += PAGE_SIZE;
  }
  mmu_heap_lock_release(&heap);
  return s;
}

bool mmu_page_is_stale(void *page) {
  return 0 != (mmu_lookup_pte(page) & MMU_FLAG_STALE);
}

bool mmu_guardpage_lookup(void *address, struct mmu_guardpage_info *out) {
  vaddr_t guard = (vaddr_t)address & ~((vaddr_t)0xFFF);
  if (!(mmu_lookup_pte((void *)guard) & MMU_FLAG_GUARD)) {
    return false;
  }

  out->start = NULL;
  out->size = 0;
  out->distance = 0;
  out->trailing = false;

  // The region's own pages are the mapped ones, so whichever neighbour is
  // present says which end of it this guard page is.
  if (mmu_lookup_pte((void *)(guard + PAGE_SIZE)) & MMU_FLAG_PRESENT) {
    out->start = (void *)(guard + PAGE_SIZE);
    out->size = mmu_get_kernel_guardpage_allocation_size(out->start);
    out->distance = (guard + PAGE_SIZE) - (vaddr_t)address;
    return true;
  }
  if (mmu_lookup_pte((void *)(guard - PAGE_SIZE)) & MMU_FLAG_PRESENT) {
    vaddr_t start = guard - PAGE_SIZE;
    while (mmu_lookup_pte((void *)(start - PAGE_SIZE)) & MMU_FLAG_PRESENT) {
      start -= PAGE_SIZE;
    }
    out->start = (void *)start;
    out->size = guard - start;
    out->distance = (vaddr_t)address - guard + 1;
    out->trailing = true;
  }
  return true;
}

// Guard-paged allocations are packed into one window so neighbours share
// page tables. Next fit: a freed range is not handed out again until the
// cursor has come all the way round.
#define GUARD_WINDOW_BYTES ((size_t)64 << 30)
static vaddr_t guard_window_base;
static vaddr_t guard_window_cursor;

// Whether `address` shares a page table with the newest allocation, which
// the next allocation most likely lands beside.
static bool guard_window_cursor_table(const struct mmu_heap_held *heap,
                                      vaddr_t address) {
  sa_assert_check(heap->live);
  vaddr_t mask = ~(vaddr_t)(MMU_PT_RANGE - 1);
  return guard_window_cursor > guard_window_base &&
         (address & mask) == ((guard_window_cursor - 1) & mask);
}

// NULL when the window has no room.
static void *guard_window_place(const struct mmu_heap_held *heap,
                                size_t length) {
  sa_assert_check(heap->live);
  if (!guard_window_base) {
    void *base = mmu_reserve_random_virtual(GUARD_WINDOW_BYTES, MMU_PT_RANGE);
    if (!base) {
      return NULL;
    }
    guard_window_base = guard_window_cursor = (vaddr_t)base;
  }
  vaddr_t end = guard_window_base + GUARD_WINDOW_BYTES;
  vaddr_t p = guard_window_cursor;
  bool wrapped = false;
  for (;;) {
    if (length > end - p) {
      if (wrapped) {
        return NULL;
      }
      wrapped = true;
      p = guard_window_base;
      continue;
    }
    struct mmu_walk walk = heap_walk(heap);
    vaddr_t claimed = first_claimed_page(&walk, p, p + length);
    if (p + length == claimed) {
      vaddr_t left = guard_window_cursor;
      guard_window_cursor = p + length;
      // Nothing else revisits the table the cursor just left once it is
      // empty.
      if (left > guard_window_base &&
          !guard_window_cursor_table(heap, left - 1)) {
        maybe_free_empty_tables(heap, (void *)(left - 1));
      }
      return (void *)p;
    }
    p = claimed + PAGE_SIZE;
  }
}

// Whether [p, end) has every page table it needs already.
static bool page_tables_exist(const struct mmu_heap_held *heap, vaddr_t p,
                              vaddr_t end) {
  for (p &= ~(MMU_PT_RANGE - 1); p < end; p += MMU_PT_RANGE) {
    if (!get_page(heap, (void *)p, NULL)) {
      return false;
    }
  }
  return true;
}

void *mmu_alloc_kernel_with_guardpage(size_t length, struct object *alloc) {
  size_t l = align_up_int(length, PAGE_SIZE);
  // One hold from picking the region to claiming the last page of it.
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  void *first = guard_window_place(&heap, l + PAGE_SIZE * 2);
  if (!first) {
    vaddr_t placed;
    if (!place_random_kernel_region(&heap, l + PAGE_SIZE * 2, &placed)) {
      mmu_heap_lock_release(&heap);
      return NULL;
    }
    first = (void *)placed;
  }
  void *data = (void *)((vaddr_t)first + PAGE_SIZE);
  void *last = (void *)((vaddr_t)data + l);
  bool new_tables =
      !page_tables_exist(&heap, (vaddr_t)first, (vaddr_t)last + PAGE_SIZE);
  if (!guardpage_claim(&heap, first)) {
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  if (!guardpage_claim(&heap, last)) {
    mmu_unmap_frames(first, PAGE_SIZE, false);
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  if (!mmu_allocate_region(data, l, MMU_FLAG_RW, alloc)) {
    mmu_unmap_frames(first, PAGE_SIZE, false);
    mmu_unmap_frames(last, PAGE_SIZE, false);
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  // A new table can land in a directory entry this core still caches from
  // a table maybe_free_empty_tables() released.
  if (new_tables) {
    flush_tlb();
  }
  mmu_heap_lock_release(&heap);
  return (void *)((vaddr_t)data + (l - length));
}

// Pages a core maps for itself alone, at addresses no other core uses: its
// own flush is then all a slot's reuse needs, where an address every core
// took turns at would need every core's.
#define TEMP_SLOTS 16
#define TEMP_REGION_BASE ((vaddr_t)0xffffff9100000000ULL)
#define TEMP_REGION_BYTES ((size_t)MAX_CORES * TEMP_SLOTS * PAGE_SIZE)
#define TEMP_TABLES (TEMP_REGION_BYTES / MMU_PT_RANGE)
_Static_assert(TEMP_REGION_BYTES % MMU_PT_RANGE == 0 &&
                   TEMP_REGION_BASE % MMU_PT_RANGE == 0,
               "temp_pte() indexes whole page tables");

// Made by temp_init() and never freed, so a slot's PTE is written without a
// walk or a lock.
static struct PT *temp_tables[TEMP_TABLES];

static bool in_temp_region(vaddr_t address) {
  return address >= TEMP_REGION_BASE &&
         address < TEMP_REGION_BASE + TEMP_REGION_BYTES;
}

static void temp_init(void) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  for (u64 t = 0; t < TEMP_TABLES; t++) {
    struct pt_held held;
    bool made = pt_ensure(&heap, mmu_get_active_directory(),
                          TEMP_REGION_BASE + t * MMU_PT_RANGE, &held);
    sa_assert_check(made);
    temp_tables[t] = held.pt;
    pt_release_hold(&heap, &held);
  }
  mmu_heap_lock_release(&heap);
}

static u64 temp_index(u64 slot) {
  return (u64)core_id_get() * TEMP_SLOTS + slot;
}

static void *temp_slot(u64 slot) {
  return (void *)(TEMP_REGION_BASE + temp_index(slot) * PAGE_SIZE);
}

static volatile u64 *temp_pte(u64 slot) {
  u64 i = temp_index(slot);
  return &temp_tables[i / 512]->page[i % 512];
}

// Interrupts masked from the map to the unmap, so nothing else on this core
// can reach for the same slot.
static void *temp_map(u64 slot, paddr_t frame) {
  volatile u64 *pte = temp_pte(slot);
  sa_assert_check(!(*pte & MMU_FLAG_PRESENT));
  pte_write(pte, (frame & ~(u64)0xFFF) | MMU_FLAG_RW | MMU_FLAG_PRESENT);
  return temp_slot(slot);
}

// Unmaps this core's first `count` slots.
static void temp_unmap(u64 count) {
  for (u64 slot = 0; slot < count; slot++) {
    pte_write(temp_pte(slot), 0);
    __asm__ volatile("invlpg (%0)" : : "r"(temp_slot(slot)) : "memory");
  }
}

static void copy_frame(paddr_t to, paddr_t from) {
  bool was_enabled = flags_interrupts_enabled();
  interrupts_disable();
  void *dst = temp_map(0, to);
  void *src = temp_map(1, from);
  memcpy(dst, src, PAGE_SIZE);
  temp_unmap(2);
  if (was_enabled) {
    interrupts_enable();
  }
}

// Zeroes `frames`, or the run from `run` if it is NULL.
static void zero_frames(const paddr_t *frames, paddr_t run, u64 count) {
  bool was_enabled = flags_interrupts_enabled();
  interrupts_disable();
  for (u64 done = 0; done < count;) {
    u64 n = 0;
    for (; n < TEMP_SLOTS && done + n < count; n++) {
      paddr_t frame = frames ? frames[done + n] : run + (done + n) * PAGE_SIZE;
      temp_map(n, frame);
    }
    for (u64 slot = 0; slot < n; slot++) {
      memset(temp_slot(slot), 0, PAGE_SIZE);
    }
    temp_unmap(n);
    done += n;
  }
  if (was_enabled) {
    interrupts_enable();
  }
}

bool mmu_dma_alloc(size_t size, struct object *alloc, paddr_t *out) {
  u64 num_frames;
  if (!mmu_frames_for_bytes(size, &num_frames)) {
    return false;
  }
  paddr_t physical;
  if (!frame_alloc_contiguous(num_frames, alloc, &physical)) {
    return false;
  }
  // dma_mmap() maps these frames straight into userland.
  zero_frames(NULL, physical, num_frames);
  *out = physical;
  return true;
}

void mmu_dma_free(paddr_t physical, size_t size) {
  size_t l = align_up_int(size, PAGE_SIZE);
  for (size_t i = 0; i < l; i += PAGE_SIZE) {
    frame_free(physical + i);
  }
}

void *mmu_map_frame_array_to_region(const paddr_t *frames, u64 count,
                                    void *virtual, u64 flags,
                                    struct object *payer) {
  return map_frames(virtual, count, frames, 0, flags, payer) ? virtual : NULL;
}

void mmu_zero_frames(const paddr_t *frames, u64 count) {
  zero_frames(frames, 0, count);
}

static bool allocate_user_region(const struct mmu_user_held *writer,
                                 void *address, size_t length, u64 flags,
                                 struct object *alloc);

WARN_UNUSED err_t mmu_setup_user_random_region(void *address, size_t length,
                                               bool allocate, u64 flags,
                                               struct object *alloc,
                                               void **out) {
  // TODO: place the region near `address` when one is given.
  (void)address;
  if (0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct mmu_user_held writer = user_write_lock();
  vaddr_t candidate;
  bool placed = user_range_place(&writer, length, &candidate);
  for (int attempt = 0; !placed && attempt < 64; attempt++) {
    candidate =
        MMU_USER_SPACE_FLOOR +
        csprng_core_get_uniform(MMU_USER_MAP_LIMIT - MMU_USER_SPACE_FLOOR - 1);
    sa_assert_check(candidate < MMU_USER_MAP_LIMIT);
    candidate &= ~(u64)0xFFF;
    vaddr_t end;
    if (__builtin_add_overflow(candidate, length, &end)) {
      continue;
    }
    if (end > MMU_USER_MAP_LIMIT) {
      continue;
    }
    placed = user_region_free(&writer, (void *)candidate, length);
  }
  if (!placed) {
    user_write_unlock(&writer);
    return ERROR_NO_MEMORY;
  }
  if (allocate) {
    if (!allocate_user_region(&writer, (void *)candidate, length, flags,
                              alloc)) {
      user_write_unlock(&writer);
      return ERROR_NO_MEMORY;
    }
    flush_tlb();
  }
  user_write_unlock(&writer);
  ASSIGN_PTR(out, (void *)candidate);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t mmu_setup_user_fixed_region(void *address, size_t length,
                                              bool allocate, u64 flags,
                                              struct object *alloc) {
  vaddr_t start = (vaddr_t)address;
  if (0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (0 != start % PAGE_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (start < MMU_USER_SPACE_FLOOR) {
    return ERROR_INVALID_ARGUMENT;
  }
  vaddr_t end;
  if (__builtin_add_overflow(start, length, &end)) {
    return ERROR_INVALID_ARGUMENT;
  }
  // MMU_USER_MAP_LIMIT is page-aligned, so aligning `end` cannot cross it.
  if (end > MMU_USER_MAP_LIMIT) {
    return ERROR_INVALID_ARGUMENT;
  }
  end = align_up_int(end, PAGE_SIZE);

  struct mmu_user_held writer = user_write_lock();
  if (!user_region_free(&writer, address, end - start)) {
    user_write_unlock(&writer);
    return ERROR_MMAP_INVALID_MAP;
  }
  if (allocate) {
    if (!allocate_user_region(&writer, address, length, flags, alloc)) {
      user_write_unlock(&writer);
      return ERROR_NO_MEMORY;
    }
    flush_tlb();
  }
  user_write_unlock(&writer);
  return ERROR_SUCCESS;
}

void *ksbrk(size_t length, struct object *alloc) {
  if (0 == length) {
    return NULL;
  }
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  heap_end = mmu_find_free_virtual_region(&heap, length);
  allocate_next_pt(&heap, heap_end);
  heap_end = mmu_find_free_virtual_region(&heap, length);
  void *rc = heap_end;
  if (!mmu_allocate_region(rc, length, MMU_FLAG_RW | MMU_FLAG_PRESENT, alloc)) {
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  memset(rc, 0, align_up_int(length, PAGE_SIZE));
  mmu_heap_lock_release(&heap);
  return rc;
}

static bool virtual_to_physical(const struct mmu_heap_held *heap, void *address,
                                paddr_t *out) {
  u64 *page = get_page(heap, address, NULL);
  if (!page) {
    return false;
  }
  if (!(*page & MMU_FLAG_PRESENT)) {
    return false;
  }
  *out = (*page & ~(u64)0xFFF) | ((vaddr_t)address & 0xFFF);
  return true;
}

bool mmu_kernel_virtual_to_physical(void *address, paddr_t *out) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  bool mapped = virtual_to_physical(&heap, address, out);
  mmu_heap_lock_release(&heap);
  return mapped;
}

// Bump allocator for page tables. Not on heap_end: map_page() reaches it
// mid-way through mapping a heap_end address, which a nested search would take.
// Grown before it runs out, so a growth's own tables fit in what is left.
#define PT_META_SEED_SIZE (256 * 1024)
static u8 pt_meta_seed[PT_META_SEED_SIZE] __attribute__((aligned(PAGE_SIZE)));

#define PT_META_GROWTH_SIZE (64 * 1024)
// Covers a growth batch's own PDPT + PDT + PT (8KiB + 8KiB + 4KiB). Must stay
// well below PT_META_GROWTH_SIZE, or every allocation after a growth grows.
#define PT_META_SAFETY_MARGIN (24 * 1024)

// Batches are not physically contiguous: the hardware reads only the first
// page of a table.
static void *pt_meta_virtual = NULL;
static size_t pt_meta_used = 0;
static size_t pt_meta_size = 0;

// Frames the pool holds now, free slots and the seed included.
static size_t pt_meta_held_bytes = 0;

// A safe_allocation() nested in pt_meta_grow() trusts PT_META_SAFETY_MARGIN
// rather than growing again.
static bool pt_meta_growing = false;

#define PT_META_REGION_BASE ((void *)0xffffff9000000000ULL)
#define PT_META_REGION_BYTES ((size_t)64 << 20)
static void *pt_meta_region_next = PT_META_REGION_BASE;

// pt_meta_seed's frames are the kernel image's and never reach the bitmap.
static bool pt_meta_owns(const void *p) {
  return (vaddr_t)p >= (vaddr_t)PT_META_REGION_BASE &&
         (vaddr_t)p < (vaddr_t)pt_meta_region_next;
}

// Claimed entries in each pool page that is a page
// table, so maybe_free_empty_tables() need not scan it.
static u16 pt_live[PT_META_REGION_BYTES / PAGE_SIZE];

static u16 *pt_live_slot(const volatile void *entry) {
  vaddr_t page = (vaddr_t)entry & ~(vaddr_t)(PAGE_SIZE - 1);
  if (!pt_meta_owns((const void *)page)) {
    return NULL;
  }
  return &pt_live[(page - (vaddr_t)PT_META_REGION_BASE) / PAGE_SIZE];
}

static void pt_live_reset(void *slot, size_t length) {
  if (!pt_meta_owns(slot)) {
    return;
  }
  u16 *live = pt_live_slot(slot);
  memset(live, 0, (length / PAGE_SIZE) * sizeof(*live));
}

static inline bool pte_claimed(u64 entry) {
  return 0 != (entry & (MMU_FLAG_PRESENT | MMU_FLAG_GUARD | MMU_FLAG_STALE));
}

// Every page-table entry write that can claim or release an entry goes
// through here, or pt_live[] goes stale and a table still in use is freed.
static void pte_write(volatile u64 *pte, u64 value) {
  assert_not_writable_fake(value);
  bool was = pte_claimed(*pte);
  bool now = pte_claimed(value);
  *pte = value;
  if (was == now) {
    return;
  }
  u16 *live = pt_live_slot(pte);
  if (!live) {
    return;
  }
  u16 n = now ? __atomic_add_fetch(live, 1, __ATOMIC_RELAXED)
              : __atomic_sub_fetch(live, 1, __ATOMIC_RELAXED);
  sa_assert_check(n <= 512);
}

// Released slots, oldest first, by size class: one page for a PT, two for the
// rest. A slot keeps its frames here; a full ring unbacks its oldest.
#define PT_META_FREE_CAP 2048
struct pt_meta_free_ring {
  void *slot[PT_META_FREE_CAP];
  u32 tag[PT_META_FREE_CAP];
  size_t head;
  size_t count;
};
static struct pt_meta_free_ring pt_meta_free_1;
static struct pt_meta_free_ring pt_meta_free_2;

static struct pt_meta_free_ring *pt_meta_free_list(size_t pages) {
  if (1 == pages) {
    return &pt_meta_free_1;
  }
  if (2 == pages) {
    return &pt_meta_free_2;
  }
  return NULL;
}

// Not mmu_unmap_frames(): its table reclaim would re-enter safe_allocation().
// The flush comes before the frees and before the caller maps `slot` again:
// any core may have cached a translation of `slot` while it was mapped.
static void pt_meta_slot_unmap(const struct mmu_heap_held *heap, void *slot,
                               size_t pages) {
  paddr_t frames[PT_META_GROWTH_SIZE / PAGE_SIZE];
  sa_assert_check(pages <= sizeof(frames) / sizeof(frames[0]));
  for (size_t i = 0; i < pages; i++) {
    u64 *pte = get_page(heap, (void *)((vaddr_t)slot + i * PAGE_SIZE), NULL);
    sa_assert_check(pte);
    frames[i] = *pte & ~(u64)0xFFF;
    pte_write(pte, 0);
  }
  tlb_flush_everywhere();
  for (size_t i = 0; i < pages; i++) {
    if (!is_fake_allocation_frame(frames[i])) {
      frame_free(frames[i]);
      pt_meta_held_bytes -= PAGE_SIZE;
    }
  }
}

#define PT_META_REGION_PAGES (PT_META_REGION_BYTES / PAGE_SIZE)

// Slots whose frames a full ring gave back, by size class, one bit at each
// slot's first page. pt_meta_slot_unmap() leaves the region's own tables, so
// pt_meta_reback() can map them again without allocating.
static u64 pt_meta_unbacked[2][PT_META_REGION_PAGES / 64];
static u64 pt_meta_unbacked_count[2];

static void pt_meta_unbacked_add(const struct mmu_heap_held *heap, void *slot,
                                 size_t pages) {
  sa_assert_check(heap->live);
  u64 page = ((vaddr_t)slot - (vaddr_t)PT_META_REGION_BASE) / PAGE_SIZE;
  pt_meta_unbacked[pages - 1][page / 64] |= (u64)1 << (page % 64);
  pt_meta_unbacked_count[pages - 1]++;
}

// An unbacked slot of `pages` with fresh frames, or NULL.
static void *pt_meta_reback(const struct mmu_heap_held *heap, size_t pages) {
  sa_assert_check(heap->live);
  if (!pt_meta_free_list(pages)) {
    return NULL;
  }
  if (0 == pt_meta_unbacked_count[pages - 1]) {
    return NULL;
  }
  u64 *bits = pt_meta_unbacked[pages - 1];
  u64 words = ((vaddr_t)pt_meta_region_next - (vaddr_t)PT_META_REGION_BASE) /
                  PAGE_SIZE / 64 +
              1;
  if (words > PT_META_REGION_PAGES / 64) {
    words = PT_META_REGION_PAGES / 64;
  }
  for (u64 w = 0; w < words; w++) {
    if (0 == bits[w]) {
      continue;
    }
    u64 page = w * 64 + (u64)__builtin_ctzll(bits[w]);
    void *slot = (void *)((vaddr_t)PT_META_REGION_BASE + page * PAGE_SIZE);
    for (size_t i = 0; i < pages; i++) {
      paddr_t frame;
      if (!frame_alloc(&frame, 1, &kernel_allocator)) {
        pt_meta_slot_unmap(heap, slot, i);
        return NULL;
      }
      u64 *pte = get_page(heap, (void *)((vaddr_t)slot + i * PAGE_SIZE), NULL);
      if (!pte) {
        frame_free(frame);
        pt_meta_slot_unmap(heap, slot, i);
        return NULL;
      }
      pte_write(pte, frame | MMU_FLAG_RW | MMU_FLAG_PRESENT);
      pt_meta_held_bytes += PAGE_SIZE;
    }
    bits[w] &= ~((u64)1 << (page % 64));
    pt_meta_unbacked_count[pages - 1]--;
    return slot;
  }
  return NULL;
}

// Another core may still cache a paging-structure entry naming this table,
// so neither frame nor slot is reused until tlb_retired_everywhere().
static void pt_meta_release(void *table, size_t size) {
  size_t pages = align_up_int(size, PAGE_SIZE) / PAGE_SIZE;
  struct pt_meta_free_ring *ring = pt_meta_free_list(pages);
  sa_assert_check(ring);

  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  if (ring->count == PT_META_FREE_CAP) {
    if (!tlb_retired_everywhere(ring->tag[ring->head])) {
      tlb_flush_everywhere();
    }
    void *oldest = ring->slot[ring->head];
    if (pt_meta_owns(oldest)) {
      pt_meta_slot_unmap(&heap, oldest, pages);
      pt_meta_unbacked_add(&heap, oldest, pages);
    }
    ring->head = (ring->head + 1) % PT_META_FREE_CAP;
    ring->count--;
  }
  size_t i = (ring->head + ring->count) % PT_META_FREE_CAP;
  ring->slot[i] = table;
  ring->tag[i] = tlb_retire();
  ring->count++;
  mmu_heap_lock_release(&heap);
}

// Gives a user-half table back to the pool, and its frames back to
// kernel_allocator, which the pool holds them as, from whoever table_new()
// charged.
static void user_table_free(void *table, size_t size) {
  size_t pages = align_up_int(size, PAGE_SIZE) / PAGE_SIZE;
  for (size_t i = 0; i < pages; i++) {
    struct mmu_heap_held heap = mmu_heap_lock_acquire();
    paddr_t frame;
    bool mapped = virtual_to_physical(
        &heap, (void *)((vaddr_t)table + i * PAGE_SIZE), &frame);
    mmu_heap_lock_release(&heap);
    sa_assert_check(mapped);
    bool moved = frame_owner_move(frame, &kernel_allocator);
    sa_assert_check(moved);
  }
  pt_meta_release(table, size);
}

// Pops the oldest released slot, with the frames it was released with, or
// NULL if every core has not flushed since.
static void *pt_meta_reuse(const struct mmu_heap_held *heap, size_t pages) {
  sa_assert_check(heap->live);
  struct pt_meta_free_ring *ring = pt_meta_free_list(pages);
  if (!ring || 0 == ring->count) {
    return NULL;
  }
  if (!tlb_retired_everywhere(ring->tag[ring->head])) {
    return NULL;
  }
  void *slot = ring->slot[ring->head];
  ring->head = (ring->head + 1) % PT_META_FREE_CAP;
  ring->count--;
  // tlb_retired_everywhere() does not look at this core.
  tlb_quiesce();
  return slot;
}

static bool pt_meta_grow(const struct mmu_heap_held *heap) {
  sa_assert_check(heap->live);
  void *new_virtual = pt_meta_region_next;
  if ((vaddr_t)new_virtual + PT_META_GROWTH_SIZE >
      (vaddr_t)PT_META_REGION_BASE + PT_META_REGION_BYTES) {
    return false;
  }
  for (size_t off = 0; off < PT_META_GROWTH_SIZE; off += PAGE_SIZE) {
    paddr_t frame;
    bool mapped = false;
    if (frame_alloc(&frame, 1, &kernel_allocator)) {
      mapped =
          NULL != mmu_map_frames_to_region(
                      frame, PAGE_SIZE, (void *)((vaddr_t)new_virtual + off),
                      MMU_FLAG_RW | MMU_FLAG_PRESENT, &kernel_allocator);
      if (!mapped) {
        frame_free(frame);
      }
    }
    if (!mapped) {
      // All or nothing: PT_META_SAFETY_MARGIN counts on a whole batch.
      pt_meta_slot_unmap(heap, new_virtual, off / PAGE_SIZE);
      return false;
    }
    pt_meta_held_bytes += PAGE_SIZE;
  }
  pt_meta_region_next =
      (void *)((vaddr_t)pt_meta_region_next + PT_META_GROWTH_SIZE);
  // Nothing carves the outgoing batch again.
  for (size_t off = pt_meta_used; pt_meta_virtual && off < pt_meta_size;
       off += PAGE_SIZE) {
    pt_meta_release((void *)((vaddr_t)pt_meta_virtual + off), PAGE_SIZE);
  }
  pt_meta_virtual = new_virtual;
  pt_meta_size = PT_META_GROWTH_SIZE;
  pt_meta_used = 0;
  return true;
}

static void mmu_pt_meta_prewarm(int batches) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  for (int i = 0; i < batches; i++) {
    pt_meta_growing = true;
    bool grew = pt_meta_grow(&heap);
    sa_assert_check(grew);
    pt_meta_growing = false;
  }
  mmu_heap_lock_release(&heap);
}

u64 mmu_pt_meta_held_bytes(void) {
  return (u64)pt_meta_held_bytes;
}

static void *safe_allocation(size_t length, paddr_t *physical) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();

  // A table's physical address must be its frame's own.
  length = align_up_int(length, PAGE_SIZE);

  // A released slot before a fresh one, so the pool stops growing once it
  // has seen its peak.
  if (!pt_meta_virtual) {
    pt_meta_virtual = pt_meta_seed;
    pt_meta_size = PT_META_SEED_SIZE;
    pt_meta_used = 0;
    pt_meta_held_bytes += PT_META_SEED_SIZE;
  }
  bool low = !pt_meta_growing &&
             pt_meta_size - pt_meta_used < length + PT_META_SAFETY_MARGIN;

  void *reused = pt_meta_reuse(&heap, length / PAGE_SIZE);
  if (!reused && low) {
    reused = pt_meta_reback(&heap, length / PAGE_SIZE);
  }
  if (reused) {
    memset(reused, 0, length);
    pt_live_reset(reused, length);
    if (physical) {
      bool mapped = virtual_to_physical(&heap, reused, physical);
      sa_assert_check(mapped);
    }
    mmu_heap_lock_release(&heap);
    return reused;
  }

  if (low) {
    pt_meta_growing = true;
    bool grew = pt_meta_grow(&heap);
    pt_meta_growing = false;
    if (!grew) {
      mmu_heap_lock_release(&heap);
      return NULL;
    }
  }

  // Fires when PT_META_SAFETY_MARGIN is too small for a nested call.
  sa_assert_check(pt_meta_size - pt_meta_used >= length);

  void *r = (void *)((vaddr_t)pt_meta_virtual + pt_meta_used);
  pt_meta_used += length;

  memset(r, 0, length);
  pt_live_reset(r, length);
  if (physical) {
    bool mapped = virtual_to_physical(&heap, r, physical);
    sa_assert_check(mapped);
  }
  mmu_heap_lock_release(&heap);
  return r;
}

// A zeroed table from the pool, its frames charged to `payer`. NULL when the
// pool is out or `payer` cannot afford them.
static void *table_new(size_t size, paddr_t *physical, struct object *payer) {
  sa_assert_check(payer);
  void *table = safe_allocation(size, physical);
  if (!table) {
    return NULL;
  }
  if (&kernel_allocator == payer) {
    return table;
  }
  size_t pages = align_up_int(size, PAGE_SIZE) / PAGE_SIZE;
  for (size_t i = 0; i < pages; i++) {
    struct mmu_heap_held heap = mmu_heap_lock_acquire();
    paddr_t frame;
    bool mapped = virtual_to_physical(
        &heap, (void *)((vaddr_t)table + i * PAGE_SIZE), &frame);
    mmu_heap_lock_release(&heap);
    sa_assert_check(mapped);
    if (!frame_owner_move(frame, payer)) {
      // Hands back what moved before this one.
      user_table_free(table, size);
      return NULL;
    }
  }
  return table;
}

// Undoes table_new().
static void table_unmake(void *table, size_t size, struct object *payer) {
  if (&kernel_allocator == payer) {
    pt_meta_release(table, size);
    return;
  }
  user_table_free(table, size);
}

// The table holding `address`'s entry in `dir`, made if absent and charged to
// `payer`. NULL, with nothing made, when one could not be allocated.
// `address` is held, or under its directory's write side, or in a directory
// no other core reaches.
static struct PT *pt_build(struct mmu_directory *dir, vaddr_t address,
                           struct object *payer) {
  u64 pml4t_index = (address >> 39) & 0x1FF;
  u64 pdpt_index = (address >> 30) & 0x1FF;
  u64 pdt_index = (address >> 21) & 0x1FF;

  // RW and USER are ANDed across every level: the tables grant both and the
  // page's own entry decides. The kernel half grants no USER at any level.
  u64 flags = MMU_FLAG_PRESENT | MMU_FLAG_RW;
  if (address < MMU_USER_SPACE_LIMIT) {
    flags |= MMU_FLAG_USER;
  }

  struct PML4T *pml4t = dir->pml4t;
  struct PDPT *made_pdpt = NULL;
  if (!(pml4t->physical[pml4t_index] & MMU_FLAG_PRESENT)) {
    paddr_t physical;
    made_pdpt = table_new(sizeof(struct PDPT), &physical, payer);
    if (!made_pdpt) {
      return NULL;
    }
    pml4t->physical[pml4t_index] = physical | flags;
    pml4t->pdpt[pml4t_index] = made_pdpt;
  }

  struct PDPT *pdpt = pml4t->pdpt[pml4t_index];
  struct PDT *made_pdt = NULL;
  if (!(pdpt->physical[pdpt_index] & MMU_FLAG_PRESENT)) {
    paddr_t physical;
    made_pdt = table_new(sizeof(struct PDT), &physical, payer);
    if (made_pdt) {
      pdpt->physical[pdpt_index] = physical | flags;
      pdpt->pdt[pdpt_index] = made_pdt;
    }
  }

  struct PDT *pdt = (pdpt->physical[pdpt_index] & MMU_FLAG_PRESENT)
                        ? pdpt->pdt[pdpt_index]
                        : NULL;
  if (pdt && !(pdt->physical[pdt_index] & MMU_FLAG_PRESENT)) {
    paddr_t physical;
    struct PT *made = table_new(sizeof(struct PT), &physical, payer);
    if (made) {
      pdt->physical[pdt_index] = physical | flags;
      pdt->pt[pdt_index] = made;
    }
  }
  if (pdt && (pdt->physical[pdt_index] & MMU_FLAG_PRESENT)) {
    return pdt->pt[pdt_index];
  }

  // A table made above goes back unless the allocation that failed left
  // something in it: safe_allocation() maps through here itself.
  if (made_pdt && table_is_empty(made_pdt->physical)) {
    pdpt->physical[pdpt_index] = 0;
    pdpt->pdt[pdpt_index] = NULL;
    table_unmake(made_pdt, sizeof(*made_pdt), payer);
  }
  if (made_pdpt && table_is_empty(made_pdpt->physical)) {
    pml4t->physical[pml4t_index] = 0;
    pml4t->pdpt[pml4t_index] = NULL;
    table_unmake(made_pdpt, sizeof(*made_pdpt), payer);
  }
  return NULL;
}

// The table holding `address`'s entry in `dir`, made if absent and held until
// pt_release_hold(). False, with nothing made or held, when one could not be
// allocated.
static bool pt_ensure(const struct mmu_heap_held *heap,
                      struct mmu_directory *dir, vaddr_t address,
                      struct pt_held *out) {
  sa_assert_check(heap->live);
  sa_assert_check(!mmu_is_user_range((void *)address, 1));
  sa_assert_check(pt_hold_count < PT_HOLDS);
  pt_holds[pt_hold_count++] = address;
  struct PT *pt = pt_build(dir, address, &kernel_allocator);
  if (!pt) {
    pt_hold_count--;
  }
  *out = (struct pt_held){.pt = pt, .address = address};
  return NULL != pt;
}

static void pt_release_hold(const struct mmu_heap_held *heap,
                            struct pt_held *held) {
  sa_assert_check(heap->live && held->pt);
  sa_assert_check(pt_hold_count > 0 &&
                  pt_holds[pt_hold_count - 1] == held->address);
  pt_hold_count--;
  held->pt = NULL;
}

static void allocate_next_pt(const struct mmu_heap_held *heap, void *address) {
  struct mmu_directory *dir = mmu_get_active_directory();
  vaddr_t table = (vaddr_t)address & ~(vaddr_t)(MMU_PT_RANGE - 1);
  struct pt_held held;
  if (pt_ensure(heap, dir, table, &held)) {
    pt_release_hold(heap, &held);
  }
  // Wraps to 0 from the last table of the address space.
  vaddr_t next = table + MMU_PT_RANGE;
  if (0 != next && pt_ensure(heap, dir, next, &held)) {
    pt_release_hold(heap, &held);
  }
}

void goto_function_with_stack(void (*)(void), vaddr_t);

// Takes the user write lock, which every change to a user-half table holds:
// pt_ensure() publishes a table with two separate non-atomic writes.
static bool check_fake_allocation(void *address, struct object *user_alloc);

static bool user_write_resolvable_now(void *address) {
  struct mmu_user_held held = mmu_user_read_lock(mmu_get_active_directory());
  bool r = user_write_resolvable(mmu_lookup_user_pte(&held, address));
  mmu_user_read_unlock(&held);
  return r;
}

bool mmu_check_fake_allocation(void *address) {
  struct task *task = get_current_task();
  if (!task) {
    return false;
  }
  if (!mmu_is_user_range(address, 1)) {
    return false;
  }
  for (;;) {
    struct object *user_alloc = NULL;
    bool unlock = false;
    bool resolvable = user_write_resolvable_now(address);
    if (resolvable) {
      // Before user_lock: the mapping list's lock is taken first, never after
      // it.
      unlock = task_mappings_lock_for_fault(task->process);
      user_alloc = task_alloc_for_fault(task->process, address);
    }
    bool r = check_fake_allocation(address, user_alloc);
    if (unlock) {
      task_mappings_unlock(task->process);
    }
    if (user_alloc) {
      object_release(user_alloc);
    }
    if (r || resolvable) {
      return r;
    }
    // A fork can write-protect the page between the first look and the
    // second.
    if (!user_write_resolvable_now(address)) {
      return false;
    }
  }
}

// Under the process's mappings_lock too, so *pte holds still.
static bool break_shared_frame(const struct mmu_user_held *user, void *address,
                               volatile u64 *pte, struct object *alloc) {
  sa_assert_check(user->dir && user->write);
  u64 entry = *pte;
  paddr_t frame = entry & ~(u64)0xFFF;
  if (!frame_is_shared(frame)) {
    if (frame_owner_move(frame, alloc)) {
      assert_not_writable_fake(entry | MMU_FLAG_RW);
      *pte = entry | MMU_FLAG_RW;
      // This core may still cache the entry as read-only, and a ring-0 write
      // fault is a panic.
      void *page = (void *)((vaddr_t)address & ~(vaddr_t)0xFFF);
      __asm__ volatile("invlpg (%0)" : : "r"(page) : "memory");
      if (get_current_task()->process->ever_multithreaded) {
        tlb_shootdown(mmu_get_active_directory());
      }
      return true;
    }
  }
  paddr_t copy;
  if (!frame_alloc(&copy, 1, alloc)) {
    return false;
  }
  copy_frame(copy, frame);
  assert_not_writable_fake(copy | (entry & 0xFFF) | MMU_FLAG_RW);
  *pte = copy | (entry & 0xFFF) | MMU_FLAG_RW;
  void *page = (void *)((vaddr_t)address & ~(vaddr_t)0xFFF);
  __asm__ volatile("invlpg (%0)" : : "r"(page) : "memory");
  tlb_shootdown(mmu_get_active_directory());
  frame_free(frame);
  return true;
}

static volatile u64 *user_pte(const struct mmu_user_held *writer,
                              const void *address) {
  sa_assert_check(writer->dir && writer->write);
  struct PT *pt = pt_lookup(writer->dir, (vaddr_t)address, NULL);
  return pt ? &pt->page[pt_index((vaddr_t)address)] : NULL;
}

static bool check_fake_allocation(void *address, struct object *user_alloc) {
  if (!mmu_is_user_range(address, 1)) {
    return false;
  }
  struct mmu_user_held user = user_write_lock();
  volatile u64 *ptr = user_pte(&user, address);
  if (!ptr) {
    user_write_unlock(&user);
    return false;
  }
  u64 a = *ptr;
  paddr_t frame = a & ~((u64)0xFFF);

  u16 flags = a & 0xFFF;
  if (!(flags & MMU_FLAG_PRESENT)) {
    user_write_unlock(&user);
    return false;
  }

  if (!is_fake_allocation_frame(frame)) {
    if (!user_alloc) {
      user_write_unlock(&user);
      return false;
    }
    if (!user_write_resolvable(a)) {
      user_write_unlock(&user);
      return false;
    }
    bool broken = break_shared_frame(&user, address, ptr, user_alloc);
    user_write_unlock(&user);
    return broken;
  }

  if (!(flags & MMU_FLAG_FAKE_ALLOCATION)) {
    user_write_unlock(&user);
    return false;
  }

  u64 mod = *ptr;
  mod &= 0xFFF;
  sa_assert_check(mod & MMU_FLAG_USER);
  if (!user_alloc) {
    user_write_unlock(&user);
    return false;
  }

  paddr_t new_frame;
  if (!frame_alloc(&new_frame, 1, user_alloc)) {
    // The fault stays unhandled, which page_fault() turns into SIGNAL_SEGV.
    user_write_unlock(&user);
    return false;
  }
  mod |= new_frame | MMU_FLAG_RW;
  assert_not_writable_fake(mod);
  // A sibling on another core may read the page the moment it is mapped,
  // so it is zeroed before, not through the new translation.
  if (get_current_task()->process->ever_multithreaded) {
    mmu_zero_frames(&new_frame, 1);
    *ptr = mod;
    flush_tlb();
    // Siblings may hold the unbacked page's read-only translation.
    tlb_shootdown(mmu_get_active_directory());
    user_write_unlock(&user);
    return true;
  }
  *ptr = mod;
  void *va = (void *)(((vaddr_t)address) & ~(u64)0xFFF);
  __asm__ volatile("invlpg (%0)" : : "r"(va) : "memory");
  user_write_unlock(&user);
  memset(va, 0, PAGE_SIZE);
  return true;
}

// #PF error code bits.
#define PF_WRITE (1 << 1)
#define PF_RESERVED (1 << 3)
#define PF_PKEY (1 << 5)

bool mmu_user_page_usable(const struct mmu_user_held *held, const void *address,
                          bool write) {
  u64 pte = mmu_lookup_user_pte(held, address);
  if (!(pte & MMU_FLAG_PRESENT) || !(pte & MMU_FLAG_USER)) {
    return false;
  }
  if (!write) {
    return true;
  }
  bool is_backed = !is_fake_allocation_frame(pte & ~(u64)0xFFF);
  bool is_writable = (pte & MMU_FLAG_RW);
  return is_backed && is_writable;
}

void mmu_set_user_writable(void *start, u64 length, bool writable) {
  struct mmu_user_held writer = user_write_lock();
  struct mmu_walk walk = user_walk(&writer);
  bool changed = false;
  void *end = (void *)((vaddr_t)start + length);
  for (void *at = start; at < end;) {
    u64 *page = walk_page(&walk, (vaddr_t)at, &at);
    if (!page) {
      continue;
    }
    u64 pte = *page;
    paddr_t frame = pte & ~(u64)0xFFF;
    if (!(pte & MMU_FLAG_PRESENT) || !(pte & MMU_FLAG_USER)) {
      continue;
    }
    if (is_fake_allocation_frame(frame)) {
      continue;
    }
    // A shared frame is copied by the first write instead.
    if (writable && !(pte & MMU_FLAG_SHARED)) {
      if (frame_is_shared(frame)) {
        continue;
      }
    }
    u64 now = writable ? (pte | MMU_FLAG_RW) : (pte & ~MMU_FLAG_RW);
    if (now != pte) {
      assert_not_writable_fake(now);
      *page = now;
      changed = true;
    }
  }
  if (changed) {
    flush_tlb();
    // We don't have to do this shootdown for AMD if we change from
    // readable to writeable. It is stated explicitly in the manual:
    //
    // "On current AMD64 processors, when any type of page fault
    // exception is encountered by the MMU, any cached upper-level
    // entries that lead to the faulting entry are flushed (along with
    // the TLB entry, if already cached) and the table walk is repeated
    // to confirm the page fault using the table entries in memory.
    // This is done because a table entry is allowed to be upgraded (by
    // marking it as present, or by removing its write, execute or
    // supervisor restrictions) without explicitly maintaining TLB
    // coherency. Such an upgrade will be found when the table is
    // re-walked, which resolves the fault. If the fault is confirmed on
    // the re-walk however, a page fault exception is reported, and
    // upper level entries that may have been cached on the re-walk are
    // flushed."
    // - AMD64 Architecture Programmer’s Manual Volume 2: System
    // Programming
    // 5.5.2 TLB Management
    //
    // Meanwhile in the Intel manual:
    //
    // If a paging-structure entry is modified to change the R/W flag
    // from 0 to 1, failure to perform an invalidation may result in a
    // “spurious” page-fault exception (e.g., in response to an
    // attempted write access) but no other adverse behavior. Such an
    // exception will occur at most once for each affected linear
    // address
    // - Intel® 64 and IA-32 Architectures Software Developer’s Manual
    // 5.10.4.3 Optional Invalidation
    if (!writable || !cpu_is_amd()) {
      tlb_shootdown(mmu_get_active_directory());
    }
  }
  user_write_unlock(&writer);
}

bool mmu_fault_was_stale_permission(void *address, u64 error_code) {
  if (!mmu_is_user_range(address, 1) ||
      (error_code & (PF_RESERVED | PF_PKEY))) {
    return false;
  }
  struct mmu_user_held held = mmu_user_read_lock(mmu_get_active_directory());
  u64 pte = mmu_lookup_user_pte(&held, address);
  mmu_user_read_unlock(&held);
  if (!(pte & MMU_FLAG_PRESENT) || !(pte & MMU_FLAG_USER)) {
    return false;
  }
  if ((error_code & PF_WRITE) && !(pte & MMU_FLAG_RW)) {
    return false;
  }
  vaddr_t page = (vaddr_t)address & ~(vaddr_t)0xFFF;
  __asm__ volatile("invlpg (%0)" : : "r"(page) : "memory");
  return true;
}

// False when a page table could not be allocated.
static bool map_page(const struct mmu_heap_held *heap, void *address,
                     u64 entry) {
  struct pt_held held;
  if (!pt_ensure(heap, mmu_get_active_directory(), (vaddr_t)address, &held)) {
    return false;
  }
  u64 *pte = &held.pt->page[pt_index((vaddr_t)address)];
  sa_assert_check(!pte_claimed(*pte));
  pte_write(pte, entry);
  pt_release_hold(heap, &held);
  return true;
}

// pt_build() without a hold: nothing frees a user-half table but its
// directory's write side.
static bool user_map_page(const struct mmu_user_held *writer, void *address,
                          u64 entry, struct object *payer) {
  sa_assert_check(writer->dir && writer->write);
  struct PT *pt = pt_build(writer->dir, (vaddr_t)address, payer);
  if (!pt) {
    return false;
  }
  u64 *pte = &pt->page[pt_index((vaddr_t)address)];
  sa_assert_check(!pte_claimed(*pte));
  pte_write(pte, entry);
  return true;
}

static bool allocate_user_region(const struct mmu_user_held *writer,
                                 void *address, size_t length, u64 flags,
                                 struct object *alloc) {
  sa_assert_check(0 == (vaddr_t)address % PAGE_SIZE);
  if (flags & MMU_FLAG_FAKE_ALLOCATION) {
    // Only a ring-3 fault backs a page.
    sa_assert_check(flags & MMU_FLAG_USER);
    sa_assert_check(flags & MMU_FLAG_RW);
    for (size_t i = 0x0; i < length; i += PAGE_SIZE) {
      u64 entry = fake_allocation_frame | (flags & MMU_FLAG_USER) |
                  MMU_FLAG_FAKE_ALLOCATION | MMU_FLAG_PRESENT;
      void *page = (void *)((vaddr_t)address + i);
      if (!user_map_page(writer, page, entry, alloc)) {
        mmu_unmap_frames(address, i, true);
        return false;
      }
    }
    flush_tlb();
    return true;
  }

  // One frame at a time: a long contiguous run fails to fragmentation.
  for (size_t i = 0x0; i < length; i += PAGE_SIZE) {
    paddr_t frame;
    if (!frame_alloc(&frame, 1, alloc)) {
      mmu_unmap_frames(address, i, true);
      return false;
    }
    void *page = (void *)((vaddr_t)address + i);
    if (!user_map_page(writer, page, frame | flags | MMU_FLAG_PRESENT, alloc)) {
      // Charged but in no PTE, so mmu_unmap_frames() cannot find it.
      frame_free(frame);
      mmu_unmap_frames(address, i, true);
      return false;
    }
  }
  return true;
}

static bool allocate_kernel_region(const struct mmu_heap_held *heap,
                                   void *address, size_t length, u64 flags,
                                   struct object *alloc) {
  sa_assert_check(0 == (vaddr_t)address % PAGE_SIZE);
  // Only a ring-3 fault backs a page.
  sa_assert_check(!(flags & MMU_FLAG_FAKE_ALLOCATION));
  for (size_t i = 0x0; i < length; i += PAGE_SIZE) {
    paddr_t frame;
    if (!frame_alloc(&frame, 1, alloc)) {
      mmu_unmap_frames(address, i, true);
      return false;
    }
    void *page = (void *)((vaddr_t)address + i);
    if (!map_page(heap, page, frame | flags | MMU_FLAG_PRESENT)) {
      // Charged but in no PTE, so mmu_unmap_frames() cannot find it.
      frame_free(frame);
      mmu_unmap_frames(address, i, true);
      return false;
    }
  }
  return true;
}

// The kernel half under mmu_heap_lock, or quarantine_drain() can release the
// page table an entry is about to be written into.
bool mmu_allocate_region(void *address, size_t length, u64 flags,
                         struct object *alloc) {
  struct mmu_user_held writer;
  if (user_write_lock_range(address, length, &writer)) {
    bool ok = allocate_user_region(&writer, address, length, flags, alloc);
    user_write_unlock(&writer);
    return ok;
  }
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  bool ok = allocate_kernel_region(&heap, address, length, flags, alloc);
  mmu_heap_lock_release(&heap);
  return ok;
}

// Static: this runs before kmalloc_init(). The BSP only; it becomes pid 0's
// kernel stack.
static u8 bsp_boot_stack[KERNEL_STACK_SIZE] __attribute__((aligned(PAGE_SIZE)));

vaddr_t mmu_bsp_boot_stack_top(void) {
  return (vaddr_t)(bsp_boot_stack + KERNEL_STACK_SIZE);
}

void mmu_update_stack(void (*function)(void)) {
  goto_function_with_stack(function, mmu_bsp_boot_stack_top());
}

struct mmu_directory *mmu_directory_create(struct object *alloc) {
  struct mmu_directory *dir = kmalloc_from(alloc, sizeof(struct mmu_directory));
  if (!dir) {
    return NULL;
  }
  paddr_t physical;
  struct PML4T *pml4t = table_new(sizeof(struct PML4T), &physical, alloc);
  if (!pml4t) {
    kfree(dir);
    return NULL;
  }
  dir->pml4t = pml4t;
  dir->physical = physical;
  rwlock_init(&dir->user_lock);
  dir->user_writer = NULL;
  dir->user_write_depth = 0;
  memset(&dir->ranges, 0, sizeof(dir->ranges));

  struct PML4T *kernel = orig_active_directory.pml4t;
  pml4t->pdpt[511] = kernel->pdpt[511];
  pml4t->physical[511] = kernel->physical[511];
  return dir;
}

struct mmu_user_held mmu_fork_begin(struct mmu_directory *child) {
  // No copy may be part way through a page this write-protects: it checked
  // RW before it began.
  struct mmu_user_held parent = user_write_lock();
  child->ranges = parent.dir->ranges;
  return parent;
}

void mmu_fork_end(struct mmu_user_held *parent) {
  // The parent's entries lost RW, and no core may write through one still.
  flush_tlb();
  tlb_shootdown(parent->dir);
  user_write_unlock(parent);
}

static bool fork_entry(u64 *from, u64 *to, enum mmu_fork_mode mode,
                       struct object *alloc) {
  u64 entry = *from;
  u64 flags = entry & 0xFFF;
  paddr_t frame = entry & ~(u64)0xFFF;
  sa_assert_check((MMU_FORK_ALIAS == mode) == (0 != (flags & MMU_FLAG_SHARED)));
  // An unbacked page stays unbacked: the child faults it in itself.
  bool unbacked =
      (flags & MMU_FLAG_FAKE_ALLOCATION) && is_fake_allocation_frame(frame);
  if (MMU_FORK_ALIAS == mode || unbacked) {
    pte_write(to, entry);
    return true;
  }

  // Both sides lose RW, and the first write to either copies the frame.
  if (flags & MMU_FLAG_USER) {
    bool shared = frame_share(frame);
    sa_assert_check(shared);
    pte_write(to, __atomic_and_fetch(from, ~MMU_FLAG_RW, __ATOMIC_RELAXED));
    return true;
  }

  paddr_t copy;
  if (!frame_alloc(&copy, 1, alloc)) {
    return false;
  }
  pte_write(to, copy | flags);
  copy_frame(copy, frame);
  return true;
}

bool mmu_fork_range(const struct mmu_user_held *parent,
                    struct mmu_directory *child, void *start, u64 length,
                    enum mmu_fork_mode mode, struct object *alloc) {
  sa_assert_check(parent->dir && parent->write);
  vaddr_t p = (vaddr_t)start & ~(vaddr_t)(PAGE_SIZE - 1);
  vaddr_t end = align_up_int((vaddr_t)start + length, PAGE_SIZE);
  while (p < end) {
    void *next;
    struct PT *from = pt_lookup(parent->dir, p, &next);
    if (!from) {
      p = (vaddr_t)next;
      continue;
    }
    vaddr_t table_end = (p & ~(vaddr_t)(MMU_PT_RANGE - 1)) + MMU_PT_RANGE;
    vaddr_t stop = end < table_end ? end : table_end;
    struct PT *to = NULL;
    for (; p < stop; p += PAGE_SIZE) {
      u64 i = pt_index(p);
      if (!(from->page[i] & MMU_FLAG_PRESENT)) {
        continue;
      }
      if (!to) {
        to = pt_build(child, p, alloc);
        if (!to) {
          return false;
        }
      }
      if (!fork_entry(&from->page[i], &to->page[i], mode, alloc)) {
        return false;
      }
    }
  }
  return true;
}

void mmu_fork_abort(struct mmu_directory *child) {
  // Index 511 is the kernel half, which every directory aliases.
  for (int i = 0; i < 511; i++) {
    if (!(child->pml4t->physical[i] & MMU_FLAG_PRESENT)) {
      continue;
    }
    struct PDPT *pdpt = child->pml4t->pdpt[i];
    for (int j = 0; j < 512; j++) {
      if (!(pdpt->physical[j] & MMU_FLAG_PRESENT)) {
        continue;
      }
      struct PDT *pdt = pdpt->pdt[j];
      for (int k = 0; k < 512; k++) {
        if (!(pdt->physical[k] & MMU_FLAG_PRESENT)) {
          continue;
        }
        struct PT *pt = pdt->pt[k];
        for (int m = 0; m < 512; m++) {
          u64 entry = pt->page[m];
          // An object's frames are the object's to free.
          if (!(entry & MMU_FLAG_PRESENT) || (entry & MMU_FLAG_SHARED)) {
            continue;
          }
          paddr_t frame = entry & ~(u64)0xFFF;
          if (!is_fake_allocation_frame(frame)) {
            frame_free(frame);
          }
        }
        user_table_free(pt, sizeof(*pt));
      }
      user_table_free(pdt, sizeof(*pdt));
    }
    child->pml4t->physical[i] = 0;
    child->pml4t->pdpt[i] = NULL;
    user_table_free(pdpt, sizeof(*pdpt));
  }
  mmu_free_directory(child);
}

void set_cr3(paddr_t cr3);

void mmu_lazy_set_directory(struct mmu_directory *directory) {
  kernel_threads[core_id_get()].active_directory = directory;
}

void mmu_set_directory(struct mmu_directory *directory) {
  kernel_threads[core_id_get()].active_directory = directory;
  set_cr3(directory->physical);
}

void mmu_remove_identity(void) {
  struct mmu_directory *directory = mmu_get_active_directory();
  directory->pml4t->pdpt[0] = NULL;
  directory->pml4t->physical[0] = 0;
}

struct mmu_directory *mmu_get_active_directory(void) {
  return kernel_threads[core_id_get()].active_directory;
}

void mmu_enable_write_protection(void);
// CR0.WP is per core: without it a ring-0 write to an unbacked or shared user
// page lands in a frame other mappings read.
void mmu_init_new_core(void) {
  mmu_set_directory(&orig_active_directory);
  mmu_enable_write_protection();
}

#define BOOT_MAP_BYTES ((paddr_t)16 << 20)

// Past the image, boot.s's map holds only modules, which kmain2() maps
// afresh, and the multiboot information, which `tags` still reads.
static void release_boot_map(paddr_t multiboot_header, paddr_t image_end) {
  u32 info_bytes = *(u32 *)(multiboot_header + KERNEL_VIRTUAL_BASE);
  paddr_t info = multiboot_header & ~(paddr_t)(PAGE_SIZE - 1);
  paddr_t info_end = align_up_int(multiboot_header + info_bytes, PAGE_SIZE);
  frame_mark_used(info, info_end);
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  for (paddr_t p = image_end; p < BOOT_MAP_BYTES; p += PAGE_SIZE) {
    if (p >= info && p < info_end) {
      continue;
    }
    u64 *pte = get_page(&heap, (void *)(p + KERNEL_VIRTUAL_BASE), NULL);
    if (pte) {
      pte_write(pte, 0);
    }
  }
  mmu_heap_lock_release(&heap);
}

void mmu_init(paddr_t multiboot_header) {
  struct mmu_directory *active_directory = &orig_active_directory;
  kernel_threads[core_id_get()].active_directory = active_directory;

  active_directory->pml4t =
      (struct PML4T *)(((vaddr_t)&PML4T) + KERNEL_VIRTUAL_BASE);
  active_directory->physical = (paddr_t)&PML4T;
  rwlock_init(&active_directory->user_lock);
  active_directory->user_writer = NULL;
  active_directory->user_write_depth = 0;

  heap_end = align_up_ptr(&_kernel_end, 0x1000);
  heap_end = (void *)((vaddr_t)heap_end + 0x1000);

  // Before anything can be placed at random: pt_meta's growth maps into
  // this range without asking whether it is free.
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  bool reserved =
      va_reserve(&heap, (vaddr_t)PT_META_REGION_BASE, PT_META_REGION_BYTES);
  sa_assert_check(reserved);
  reserved = va_reserve(&heap, TEMP_REGION_BASE, TEMP_REGION_BYTES);
  sa_assert_check(reserved);
  mmu_heap_lock_release(&heap);

  vaddr_t addr = multiboot_header + KERNEL_VIRTUAL_BASE;
  frame_init((struct multiboot_tag *)(addr + 8));

  paddr_t image_end =
      align_up_int((vaddr_t)&_kernel_end - KERNEL_VIRTUAL_BASE, PAGE_SIZE);
  for (size_t i = 0; i < 512; i++) {
    u64 pml4e = active_directory->pml4t->physical[i];
    if (!(pml4e & MMU_FLAG_PRESENT)) {
      continue;
    }
    struct PDPT *pdpt =
        (struct PDPT *)((pml4e & ~(u64)0xFFF) + KERNEL_VIRTUAL_BASE);
    active_directory->pml4t->pdpt[i] = pdpt;

    for (size_t j = 0; j < 512; j++) {
      u64 pdpte = pdpt->physical[j];
      if (!(pdpte & MMU_FLAG_PRESENT)) {
        continue;
      }
      paddr_t pdt_frame = pdpte & ~(u64)0xFFF;
      frame_mark_used(pdt_frame, pdt_frame + PAGE_SIZE);
      struct PDT *pdt = (struct PDT *)(pdt_frame + KERNEL_VIRTUAL_BASE);
      pdpt->pdt[j] = pdt;
      for (size_t c = 0; c < 512; c++) {
        u64 pdte = pdt->physical[c];
        if (!(pdte & MMU_FLAG_PRESENT)) {
          continue;
        }
        paddr_t pt_frame = pdte & ~(u64)0xFFF;
        frame_mark_used(pt_frame, pt_frame + PAGE_SIZE);
        struct PT *pt = (struct PT *)(pt_frame + KERNEL_VIRTUAL_BASE);
        pdt->pt[c] = pt;
        if (511 == i) {
          continue;
        }
        for (int k = 0; k < 512; k++) {
          paddr_t page_frame = pt->page[k] & ~(u64)0xFFF;
          if (page_frame < image_end) {
            frame_mark_used(page_frame, page_frame + PAGE_SIZE);
          }
        }
      }
    }
  }
  release_boot_map(multiboot_header, image_end);
  frame_mark_used((paddr_t)&PML4T, (paddr_t)&PML4T + PAGE_SIZE);

  heap = mmu_heap_lock_acquire();
  for (size_t i = 0; i < 20; i++) {
    allocate_next_pt(&heap, (u8 *)heap_end + 0x1000 * 1024 * i);
  }
  mmu_heap_lock_release(&heap);

  mmu_pt_meta_prewarm(4);
  temp_init();

  mmu_enable_write_protection();
  frame_init_tables();

  paddr_t fake;
  if (!frame_alloc(&fake, 1, &kernel_allocator)) {
    panic("mmu_init: no frame for the fake allocation frame");
  }
  mmu_zero_frames(&fake, 1);
  frame_pin(fake);
  fake_allocation_frame = fake;

  flush_tlb();
}
