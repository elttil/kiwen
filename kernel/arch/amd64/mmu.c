// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/tlb.h>
#include <csprng.h>
#include <error.h>
#include <frame.h>
#include <mmu.h>
#include <multiboot2.h>
#include <rwlock.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sv.h>
#include <sys/mman.h>

#include <kprintf.h>

void flush_tlb(void);

// Passed by pointer: a copy would still read live after the release.
struct mmu_heap_held {
  bool live;
};

// Forward-declared so mmu_lookup_pte() below can use it; defined with
// mmu_heap_lock itself.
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
                          u64 entry);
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

// extern void *Realm64;
// extern void *_kernel_start;
extern void *_kernel_end;

#define KERNEL_VIRTUAL_BASE ((vaddr_t)0xFFFFFF8000000000ULL)

// First address of the canonical hole. Everything below it is both
// canonical and, being well below KERNEL_VMA, user space - so one bound
// check rejects non-canonical garbage and kernel addresses at once.
#define MMU_USER_SPACE_LIMIT ((vaddr_t)0x0000800000000000ULL)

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

// Whether [ptr, ptr+length) lies entirely below the canonical hole. A
// bound check only: says nothing about whether any of it is mapped, so it
// answers for an address about to be allocated as well as one about to be
// read.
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
      (void)mmu_check_fake_allocation((void *)page, true);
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

// Same walk as mmu_user_range_accessible, minus the user-space bound and
// MMU_FLAG_USER checks, for kernel code about to dereference a pointer it
// does not fully trust. A page-table lookup, not an access, so it is safe
// to call on the pointer itself. The kernel's own structures are never
// user-accessible, hence no MMU_FLAG_USER requirement.
bool mmu_kernel_pointer_mapped(const void *ptr, size_t length) {
  if (0 == length) {
    return true;
  }

  vaddr_t start = (vaddr_t)ptr;
  vaddr_t end;
  if (__builtin_add_overflow(start, (vaddr_t)length, &end)) {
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

struct mmu_directory orig_active_directory;

// The one lock for every path that walks or mutates the shared kernel
// page tables, plus the heap_end/pt_meta bookkeeping that decides where
// in them to walk. Both sides must be under the same lock: pt_ensure()
// publishes a fresh page table with two separate non-atomic writes
// (physical[idx], then pdpt/pdt/pt[idx]), and get_page()'s read path can
// otherwise observe the first without the second and follow a null
// pointer.
//
// Reentrant because the heap_end/pt_meta call graph is intentionally
// recursive on one core
// (safe_allocation -> pt_meta_grow -> mmu_map_frames -> safe_allocation).
// Tracks owner core and depth, so a different core blocks for real while
// same-core nesting passes through.
static lock_t mmu_heap_lock;
static volatile int mmu_heap_lock_owner = -1;
static volatile int mmu_heap_lock_depth = 0;
// Whether the outermost acquire found interrupts enabled, and so should
// turn them back on when depth returns to 0. irq_handler() reaches
// this lock with IF=0 (the ISR prologue clis and relies on iretq's flag
// restore), and an unconditional sti on release would re-enable
// interrupts mid-ISR, before EOI.
static volatile bool mmu_heap_lock_restore_if = false;

static inline bool flags_interrupts_enabled(void) {
  u64 flags;
  __asm__ volatile("pushfq\n\tpop %0" : "=r"(flags));
  return 0 != (flags & (1ull << 9));
}

// The owner check and the acquire-plus-record must be atomic with respect
// to this core's own interrupts, not just to other cores. An interrupt
// landing between lock_acquire() and the write to mmu_heap_lock_owner
// can run a handler that calls back in, read a stale owner, and
// lock_acquire() a raw spinlock this core already holds.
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
  rwlock_read_acquire(&dir->user_lock);
  return (struct mmu_user_held){.dir = dir, .write = false};
}

void mmu_user_read_unlock(struct mmu_user_held *held) {
  sa_assert_check(held->dir && !held->write);
  rwlock_read_release(&held->dir->user_lock);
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
static paddr_t virtual_to_physical(const struct mmu_heap_held *heap,
                                   void *address, bool *exists);

void *heap_end;

void dump_backtrace(u32 max_frames);

// Address space handed out wholesale to a subsystem that subdivides it
// itself - kheap's region and pt_meta's. The pages inside one are unmapped
// until it carves them, so the page tables read free and
// mmu_is_region_free() would hand the same range to an unrelated caller. GUARD
// cannot express this: map_page() takes a GUARD page as occupied too, so the
// owner could not map into its own reservation.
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

// A free kernel-half range at random, or 0.
static vaddr_t place_random_kernel_region(const struct mmu_heap_held *heap,
                                          size_t length) {
  for (int attempt = 0; 0 != length && attempt < 64; attempt++) {
    vaddr_t candidate =
        csprng_core_get_uniform(0xffffffffffffffff - KERNEL_VIRTUAL_BASE) +
        KERNEL_VIRTUAL_BASE;
    sa_assert_check(candidate >= KERNEL_VIRTUAL_BASE);
    candidate &= ~(u64)0xFFF;
    if (mmu_is_region_free(heap, (void *)candidate, length)) {
      return candidate;
    }
  }
  return 0;
}

void *mmu_reserve_random_virtual(size_t length, size_t alignment) {
  // One hold across both: the placement only finds the range free, and
  // nothing else may be handed it before the reservation lands.
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  vaddr_t base = place_random_kernel_region(&heap, length + alignment);
  if (!base) {
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  vaddr_t aligned = align_up_int(base, alignment);
  bool ok = va_reserve(&heap, aligned, length);
  mmu_heap_lock_release(&heap);
  return ok ? (void *)aligned : NULL;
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

// One of the open ranges at random, opening a new one when none is; -1 when
// every slot holds a full range.
static int user_range_pick(const struct mmu_user_held *writer,
                           struct mmu_user_ranges *r) {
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
    return open[csprng_core_get_uniform((u64)n - 1)];
  }
  if (-1 == unused) {
    return -1;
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
      return unused;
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
// [from, end - length], or 0.
static vaddr_t first_fit(const struct mmu_walk *walk, vaddr_t from, vaddr_t end,
                         vaddr_t length) {
  vaddr_t p = from;
  while (p + length <= end) {
    vaddr_t claimed = first_claimed_page(walk, p, p + length);
    if (claimed == p + length) {
      return p;
    }
    p = first_unclaimed_page(walk, claimed, end);
  }
  return 0;
}

// A free spot for `length` in one of the directory's ranges, or 0.
static vaddr_t user_range_place(const struct mmu_user_held *writer,
                                size_t length) {
  if (length > MMU_USER_RANGE_SIZE / 4) {
    return 0;
  }
  struct mmu_user_ranges *r = &writer->dir->ranges;
  struct mmu_walk walk = user_walk(writer);
  vaddr_t aligned = align_up_int(length, PAGE_SIZE);
  u64 last_spot = (MMU_USER_RANGE_SIZE - aligned) / PAGE_SIZE;
  int slot;
  while (-1 != (slot = user_range_pick(writer, r))) {
    vaddr_t base = r->base[slot];
    vaddr_t from = 0;
    for (int i = 0; i < USER_RANGE_PROBES; i++) {
      from = base + csprng_core_get_uniform(last_spot) * PAGE_SIZE;
      if (user_region_free(writer, (void *)from, length)) {
        return from;
      }
    }
    vaddr_t fit = first_fit(&walk, from, base + MMU_USER_RANGE_SIZE, aligned);
    if (!fit) {
      fit = first_fit(&walk, base, from + aligned, aligned);
    }
    if (fit && user_region_free(writer, (void *)fit, length)) {
      return fit;
    }
    r->full |= 1u << slot;
    r->freed[slot] = 0;
  }
  return 0;
}

static void *mmu_find_free_virtual_region(const struct mmu_heap_held *heap,
                                          size_t length) {
  sa_assert_check(heap->live);
  for (size_t offset = 0;; offset += PAGE_SIZE) {
    if (mmu_is_region_free(heap, (void *)((vaddr_t)heap_end + offset),
                           length)) {
      void *r = (void *)((vaddr_t)heap_end + offset);
      if (PAGE_SIZE == length) {
        heap_end = (void *)((vaddr_t)heap_end + offset + length);
      }
      return r;
    }
  }
  sa_assert_check(0);
  return NULL;
}

// Maps `count` pages at `virtual`: frames[i], or the run from `run` when
// `frames` is NULL. False when a page table could not be allocated. The
// frames belong to the caller, so the unwind unmaps without freeing.
static bool map_frames(void *virtual, u64 count, const paddr_t *frames,
                       paddr_t run, u64 flags) {
  struct mmu_user_held writer;
  bool user = user_write_lock_range(virtual, count * PAGE_SIZE, &writer);
  struct mmu_heap_held heap = {0};
  if (!user) {
    heap = mmu_heap_lock_acquire();
  }
  bool ok = true;
  for (u64 i = 0; i < count; i++) {
    paddr_t frame = frames ? frames[i] : run + i * PAGE_SIZE;
    u64 entry = (frame & ~(u64)0xFFF) | flags | MMU_FLAG_PRESENT;
    void *page = (void *)((vaddr_t)virtual + i * PAGE_SIZE);
    if (!(user ? user_map_page(&writer, page, entry)
               : map_page(&heap, page, entry))) {
      mmu_unmap_frames(virtual, i * PAGE_SIZE, false);
      ok = false;
      break;
    }
  }
  if (user) {
    user_write_unlock(&writer);
  } else {
    mmu_heap_lock_release(&heap);
  }
  return ok;
}

// `src` need not be page-aligned; `length` counts from the start of its page.
void *mmu_map_frames_to_region(paddr_t src, size_t length, void *virtual,
                               u64 flags) {
  u64 count = align_up_int(length, PAGE_SIZE) / PAGE_SIZE;
  if (!map_frames(virtual, count, NULL, src, flags)) {
    return NULL;
  }
  return (void *)((vaddr_t)virtual + (src & 0xFFF));
}

void *mmu_map_frames(paddr_t src, size_t length, u64 flags) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  void *virtual = mmu_find_free_virtual_region(&heap, length);
  void *r = mmu_map_frames_to_region(src, length, virtual, flags);
  mmu_heap_lock_release(&heap);
  return r;
}

// Frees the struct PT owning `address` if that PT no longer maps
// anything, dropping the parent PDT's reference to it first.
// Defined with the pool it belongs to, below. Returns a table's frames to
// the frame bitmap and its address range to the pool's free list.
void pt_meta_release(void *table, size_t size);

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
  pt_meta_release(pt, sizeof(*pt));

  // A held address has no PT of its own to keep these while pt_ensure() is
  // still allocating it.
  if (!table_is_empty(pdt->physical) ||
      (heap && pt_held_within((vaddr_t)address, MMU_PDT_RANGE))) {
    return;
  }
  pdpt->physical[pdpt_index] = 0;
  pdpt->pdt[pdpt_index] = NULL;
  pt_meta_release(pdt, sizeof(*pdt));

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
  pt_meta_release(pdpt, sizeof(*pdpt));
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
    // Not `frame != 0`: an unbacked MMU_FLAG_FAKE_ALLOCATION page is
    // PRESENT with the fake allocation frame, and a guard page is neither.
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
  pt_meta_release(dir->pml4t, sizeof(*dir->pml4t));
  kfree(dir);
}

void mmu_count_user_frames(struct mmu_directory *dir,
                           struct mmu_user_frame_counts *out) {
  out->private_frames = 0;
  out->shared_frames = 0;
  out->virtual_pages = 0;
  if (!dir || !dir->pml4t) {
    return;
  }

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
  // `s` already counts both guard pages, so the region to unmap is
  // exactly [first guard page, first guard page + s). Adding PAGE_SIZE*2
  // again would free past the trailing guard page into a neighbouring
  // live allocation.
  //
  // `ptr` is the caller's pointer, deliberately not page-aligned: it sits
  // inside the first data page, offset by the padding needed to butt the
  // end of the data up against the trailing guard page. Subtracting one
  // PAGE_SIZE from it lands `padding` bytes short, so round down to the
  // data region's own page first.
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
    vaddr_t placed = place_random_kernel_region(&heap, l + PAGE_SIZE * 2);
    first = (void *)placed;
  }
  if (!first) {
    mmu_heap_lock_release(&heap);
    return NULL;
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
  if (*pte & MMU_FLAG_PRESENT) {
    return NULL;
  }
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

static bool copy_frame(paddr_t to, paddr_t from) {
  bool was_enabled = flags_interrupts_enabled();
  interrupts_disable();
  void *dst = temp_map(0, to);
  void *src = dst ? temp_map(1, from) : NULL;
  if (src) {
    memcpy(dst, src, PAGE_SIZE);
  }
  temp_unmap(src ? 2 : dst ? 1 : 0);
  if (was_enabled) {
    interrupts_enable();
  }
  return NULL != src;
}

// Zeroes `frames`, or the run from `run` if it is NULL.
static bool zero_frames(const paddr_t *frames, paddr_t run, u64 count) {
  bool was_enabled = flags_interrupts_enabled();
  interrupts_disable();
  bool ok = true;
  for (u64 done = 0; ok && done < count;) {
    u64 n = 0;
    for (; n < TEMP_SLOTS && done + n < count; n++) {
      paddr_t frame = frames ? frames[done + n] : run + (done + n) * PAGE_SIZE;
      if (!temp_map(n, frame)) {
        ok = false;
        break;
      }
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
  return ok;
}

paddr_t mmu_dma_alloc(size_t size, struct object *alloc) {
  u64 num_frames;
  if (!mmu_frames_for_bytes(size, &num_frames)) {
    return 0;
  }
  paddr_t physical;
  if (!frame_alloc_contiguous(num_frames, alloc, &physical)) {
    return 0;
  }
  // dma_mmap() maps these frames straight into userland, so zero them.
  if (!zero_frames(NULL, physical, num_frames)) {
    // Unzeroed frames must never reach userland through dma_mmap(), and
    // these are already charged, so they go back rather than leak.
    mmu_dma_free(physical, num_frames * PAGE_SIZE);
    return 0;
  }
  return physical;
}

void mmu_dma_free(paddr_t physical, size_t size) {
  size_t l = align_up_int(size, PAGE_SIZE);
  for (size_t i = 0; i < l; i += PAGE_SIZE) {
    frame_free(physical + i);
  }
}

void *mmu_map_frame_array_to_region(const paddr_t *frames, u64 count,
                                    void *virtual, u64 flags) {
  return map_frames(virtual, count, frames, 0, flags) ? virtual : NULL;
}

void *mmu_map_frame_array(const paddr_t *frames, u64 count, u64 flags) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  void *virtual = mmu_find_free_virtual_region(&heap, count * PAGE_SIZE);
  void *r = mmu_map_frame_array_to_region(frames, count, virtual, flags);
  mmu_heap_lock_release(&heap);
  return r;
}

bool mmu_zero_frames(const paddr_t *frames, u64 count) {
  return zero_frames(frames, 0, count);
}

// Guards the check-then-allocate sequence below: picking a free address
// and mapping it are two steps with nothing atomic tying them together,
// and the frame allocator's lock only covers the physical bitmap. Two cores
// both finding the same region free alias two allocations onto one range.
//
// Uses mmu_heap_lock rather than a lock of its own: freeing a guard-paged
// region mutates the same shared page tables the heap_end/pt_meta side
// does, so it needs exclusion against that side too, not just against
// another allocate.

static bool allocate_region(const struct mmu_heap_held *heap,
                            const struct mmu_user_held *writer, void *address,
                            size_t length, u64 flags, struct object *alloc);

WARN_UNUSED err_t mmu_setup_user_random_region(void *address, size_t length,
                                               bool allocate, u64 flags,
                                               struct object *alloc,
                                               void **out) {
  // TODO: Use the address as a suggestion as to where the region should
  // be placed, for the NULL case the mapping will be truly random.
  (void)address;
  if (0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct mmu_user_held writer = user_write_lock();
  err_t rc = ERROR_NO_MEMORY;
  vaddr_t candidate = user_range_place(&writer, length);
  for (int attempt = 0; attempt < 64; attempt++) {
    if (0 != attempt || 0 == candidate) {
      candidate = MMU_USER_SPACE_FLOOR +
                  csprng_core_get_uniform(MMU_USER_MAP_LIMIT -
                                          MMU_USER_SPACE_FLOOR - 1);
      sa_assert_check(!(candidate >= MMU_USER_MAP_LIMIT));
      candidate &= ~(u64)0xFFF;
      vaddr_t end;
      if (__builtin_add_overflow(candidate, length, &end)) {
        continue;
      }
      if (end > MMU_USER_MAP_LIMIT) {
        continue;
      }
      if (!user_region_free(&writer, (void *)candidate, length)) {
        continue;
      }
    }
    if (allocate) {
      if (!allocate_region(NULL, &writer, (void *)candidate, length, flags,
                           alloc)) {
        break;
      }
      flush_tlb();
    }
    ASSIGN_PTR(out, (void *)candidate);
    rc = ERROR_SUCCESS;
    break;
  }
  user_write_unlock(&writer);
  return rc;
}

WARN_UNUSED err_t mmu_setup_user_fixed_region(void *address, size_t length,
                                              bool allocate, u64 flags,
                                              struct object *alloc) {
  vaddr_t start = (vaddr_t)address;
  vaddr_t end;
  // MMU_USER_MAP_LIMIT is page-aligned, so aligning `end` cannot cross it.
  if (0 == length || 0 != start % PAGE_SIZE || start < MMU_USER_SPACE_FLOOR ||
      __builtin_add_overflow(start, length, &end) || end > MMU_USER_MAP_LIMIT) {
    return ERROR_INVALID_ARGUMENT;
  }
  end = align_up_int(end, PAGE_SIZE);

  struct mmu_user_held writer = user_write_lock();
  err_t rc = ERROR_SUCCESS;
  if (!user_region_free(&writer, address, end - start)) {
    rc = ERROR_MMAP_INVALID_MAP;
  } else if (allocate) {
    if (allocate_region(NULL, &writer, address, length, flags, alloc)) {
      flush_tlb();
    } else {
      rc = ERROR_NO_MEMORY;
    }
  }
  user_write_unlock(&writer);
  return rc;
}

// FIXME: WARNING: The allocation is not guaranteed to be linear in the
// physical memory mapping.
//
void *ksbrk_physical(size_t length, paddr_t *physical, struct object *alloc) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  heap_end = mmu_find_free_virtual_region(&heap, length);
  void *rc = heap_end;

  allocate_next_pt(&heap, heap_end);
  if (0 == length) {
    mmu_heap_lock_release(&heap);
    return NULL;
  }
  heap_end = mmu_find_free_virtual_region(&heap, length);
  rc = heap_end;

  paddr_t r = 0;
  if (!mmu_allocate_region(heap_end, length, MMU_FLAG_RW | MMU_FLAG_PRESENT,
                           alloc)) {
    mmu_heap_lock_release(&heap);
    return NULL;
  }

  r = virtual_to_physical(&heap, rc, NULL);

  if (physical) {
    *physical = r;
  }

  memset(rc, 0, align_up_int(length, PAGE_SIZE));
  mmu_heap_lock_release(&heap);
  return rc;
}

void *ksbrk(size_t length, struct object *alloc) {
  return ksbrk_physical(length, NULL, alloc);
}

static paddr_t virtual_to_physical(const struct mmu_heap_held *heap,
                                   void *address, bool *exists) {
  u64 *page = get_page(heap, address, NULL);
  u64 pte = page ? *page : 0;
  bool present = 0 != (pte & MMU_FLAG_PRESENT);
  ASSIGN_PTR(exists, present);
  if (!present) {
    return 0;
  }
  return (pte & ~(u64)0xFFF) | ((vaddr_t)address & 0xFFF);
}

paddr_t mmu_kernel_virtual_to_physical(void *address, bool *exists) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  paddr_t physical = virtual_to_physical(&heap, address, exists);
  mmu_heap_lock_release(&heap);
  return physical;
}

// Dedicated bump allocator for page-table metadata (PDPT/PDT/PT/PML4T),
// deliberately not sharing heap_end with the rest of this file.
//
// pt_ensure() calls safe_allocation() to create a new table, and is
// itself called from inside map_page()
// to bootstrap an address some outer caller is mid-way through mapping.
// Sharing heap_end means the inner search finds the outer call's
// not-yet-present target still free, takes it, and has to bootstrap that
// in turn - unbounded recursion.
//
// Seeded from static BSS, so the first allocations need no bootstrap at
// all, and grown preemptively: the headroom check happens before this
// call's request is carved out, leaving enough margin in the current pool
// to cover the growth batch's own bootstrap. Growing reactively, once a
// request already cannot be satisfied, is the recursive shape above.
#define PT_META_SEED_SIZE (256 * 1024)
static u8 pt_meta_seed[PT_META_SEED_SIZE] __attribute__((aligned(PAGE_SIZE)));

#define PT_META_GROWTH_SIZE (64 * 1024)
// Headroom kept in the *current* pool to cover a growth batch's own
// PDPT/PDT/PT bootstrap (at most one of each: 8KiB + 8KiB + 4KiB), not a
// floor on a fresh pool's size. Must stay comfortably below
// PT_META_GROWTH_SIZE, or every allocation after a growth triggers
// another.
#define PT_META_SAFETY_MARGIN (24 * 1024)

// Batches are virtually contiguous but not physically. Safe because every
// allocation here is a page-aligned multiple of PAGE_SIZE and the
// hardware only reads the first PAGE_SIZE of a PT/PDT/PDPT/PML4T; the
// rest is software pointers reached through the virtual mapping.
static void *pt_meta_virtual = NULL;
static size_t pt_meta_used = 0;
static size_t pt_meta_size = 0;

// Frames the pool holds now, free slots and the seed included.
static size_t pt_meta_held_bytes = 0;

// Set for the duration of a growth batch, so a nested safe_allocation()
// (from inside pt_meta_grow()'s own mmu_map_frames(), bootstrapping the
// growth target) knows not to grow a second time. pt_meta_used/
// pt_meta_size are not updated until pt_meta_grow() returns, so a nested
// call would otherwise see the same "running low" state and compound.
// It trusts PT_META_SAFETY_MARGIN instead.
static bool pt_meta_growing = false;

// Private virtual range for growth batches, sharing no mutable state with
// heap_end. pt_meta_growing only stops a nested call from *growing*; it
// does nothing about that nested call's own mmu_map_frames() finding the
// same heap_end-relative address an outer, still-in-progress
// mmu_map_frames() has not finished claiming. mmu_heap_lock cannot close
// that one either, being reentrant for the same core - only not sharing
// heap_end can. 64MB of pure address space, with no physical memory
// behind it until something maps into it.
#define PT_META_REGION_BASE ((void *)0xffffff9000000000ULL)
#define PT_META_REGION_BYTES ((size_t)64 << 20)
static void *pt_meta_region_next = PT_META_REGION_BASE;

// Whether `p` is inside a committed growth batch, and so backed by frames
// this pool obtained from frame_alloc(). Everything before the first batch
// came out of pt_meta_seed, a static array in the kernel's .bss, whose
// frames belong to the kernel image and must never reach the frame bitmap.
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

// Released slots, by size class - one page for a PT, two for everything
// else. A slot keeps its frames while it is here, so its translation never
// changes and pt_meta_reuse() hands both back together.
//
// Fixed capacity: a full ring gives up its oldest slot's frames, and the
// slot moves to pt_meta_unbacked.
//
// Oldest first: the oldest slot is the likeliest to pass
// tlb_retired_everywhere().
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

// Writes the PTEs directly rather than going through mmu_unmap_frames(),
// which would run the reclaim cascade on the pool's own address range and
// re-enter safe_allocation().
static void pt_meta_slot_unmap(const struct mmu_heap_held *heap, void *slot,
                               size_t pages) {
  for (size_t i = 0; i < pages; i++) {
    u64 *pte = get_page(heap, (void *)((vaddr_t)slot + i * PAGE_SIZE), NULL);
    if (!pte) {
      continue;
    }
    paddr_t frame = *pte & ~(u64)0xFFF;
    pte_write(pte, 0);
    if (!is_fake_allocation_frame(frame)) {
      frame_free(frame);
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
  if (!pt_meta_free_list(pages) || 0 == pt_meta_unbacked_count[pages - 1]) {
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
      bool got = frame_alloc(&frame, 1, &kernel_allocator);
      u64 *pte =
          got ? get_page(heap, (void *)((vaddr_t)slot + i * PAGE_SIZE), NULL)
              : NULL;
      if (!pte) {
        if (got) {
          frame_free(frame);
        }
        pt_meta_slot_unmap(heap, slot, i);
        flush_tlb();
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

// Returns a table to the pool, frames and all. Another core may still hold
// a cached paging-structure entry pointing at this frame as a table, so
// neither the frame nor the slot goes to anything else until every core
// has flushed since (tlb_retired_everywhere()).
//
// A full ring gives up its oldest entry's frames to make room and keeps its
// address in pt_meta_unbacked. pt_meta_seed slots never reach the frame
// bitmap: their frames belong to the kernel image.
void pt_meta_release(void *table, size_t size) {
  size_t pages = align_up_int(size, PAGE_SIZE) / PAGE_SIZE;
  struct pt_meta_free_ring *ring = pt_meta_free_list(pages);
  if (!ring) {
    return;
  }

  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  if (ring->count == PT_META_FREE_CAP) {
    if (!tlb_retired_everywhere(ring->tag[ring->head])) {
      tlb_flush_everywhere();
    }
    void *oldest = ring->slot[ring->head];
    if (pt_meta_owns(oldest)) {
      pt_meta_slot_unmap(&heap, oldest, pages);
      // tlb_retired_everywhere() skips this core, and pt_meta_reback() maps
      // the address to new frames without a flush.
      tlb_quiesce();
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

// Adds one more PT_META_GROWTH_SIZE batch. Pulled out of
// safe_allocation() so mmu_pt_meta_prewarm() below can call it
// directly.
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
          NULL != mmu_map_frames_to_region(frame, PAGE_SIZE,
                                           (void *)((vaddr_t)new_virtual + off),
                                           MMU_FLAG_RW | MMU_FLAG_PRESENT);
      if (!mapped) {
        frame_free(frame);
      }
    }
    if (!mapped) {
      // All or nothing: PT_META_SAFETY_MARGIN counts on a whole batch.
      pt_meta_slot_unmap(heap, new_virtual, off / PAGE_SIZE);
      flush_tlb();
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

// Forces `batches` worth of growth now, from an isolated context (see
// mmu_init(), which calls this before any task exists and before anything
// else has called safe_allocation). This is the preemptive half: growing
// on first demand instead puts a new batch's recursive bootstrap on the
// call stack of whatever unrelated caller happened to find the pool low.
//
// The one place a failed pt_meta_grow() still halts, and the only one where
// that is the right answer: this runs from mmu_init() on an almost empty
// machine, and a kernel that cannot build its first page tables has nothing
// to return an error to. Every later growth is propagated - see
// safe_allocation().
void mmu_pt_meta_prewarm(int batches) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  for (int i = 0; i < batches; i++) {
    pt_meta_growing = true;
    sa_assert_check(pt_meta_grow(&heap));
    pt_meta_growing = false;
  }
  mmu_heap_lock_release(&heap);
}

u64 mmu_pt_meta_held_bytes(void) {
  return (u64)pt_meta_held_bytes;
}

static void *safe_allocation(size_t length, paddr_t *physical) {
  struct mmu_heap_held heap = mmu_heap_lock_acquire();

  // PAGE_SIZE, not 16: each allocation must start on a frame boundary
  // so the physical address handed to the hardware is the frame's own.
  // Every caller already asks for a multiple of PAGE_SIZE.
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
      *physical = virtual_to_physical(&heap, reused, NULL);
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

  // Either there was room, the block above just grew, or this call is
  // nested inside that growth and is trusting PT_META_SAFETY_MARGIN. If
  // this fires the margin was too small for one nested call - widen it,
  // rather than letting a nested call grow and recurse.
  sa_assert_check(pt_meta_size - pt_meta_used >= length);

  void *r = (void *)((vaddr_t)pt_meta_virtual + pt_meta_used);
  // Looked up, not computed - batches are not physically contiguous.
  paddr_t r_physical = virtual_to_physical(&heap, r, NULL);
  pt_meta_used += length;

  memset(r, 0, length);
  pt_live_reset(r, length);
  if (physical) {
    *physical = r_physical;
  }
  mmu_heap_lock_release(&heap);
  return r;
}

// The table holding `address`'s entry in `dir`, made if absent. NULL, with
// nothing made, when one could not be allocated. `address` is held, or under
// its directory's write side, or in a directory no other core reaches.
static struct PT *pt_build(struct mmu_directory *dir, vaddr_t address) {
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
    made_pdpt = safe_allocation(sizeof(struct PDPT), &physical);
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
    made_pdt = safe_allocation(sizeof(struct PDT), &physical);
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
    struct PT *made = safe_allocation(sizeof(struct PT), &physical);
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
    pt_meta_release(made_pdt, sizeof(*made_pdt));
  }
  if (made_pdpt && table_is_empty(made_pdpt->physical)) {
    pml4t->physical[pml4t_index] = 0;
    pml4t->pdpt[pml4t_index] = NULL;
    pt_meta_release(made_pdpt, sizeof(*made_pdpt));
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
  struct PT *pt = pt_build(dir, address);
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

void *get_current_sp(void);
void *get_current_sbp(void);

void set_sp(void *);
void set_sbp(void *);

void goto_function_with_stack(void (*)(void), vaddr_t);

size_t total_region_allocation = 0;

// Takes the user write lock, which every change to a user-half table holds:
// pt_ensure() publishes a table with two separate non-atomic writes.
static bool check_fake_allocation(void *address, bool allocate,
                                  struct object *user_alloc);

static bool user_write_resolvable_now(void *address) {
  struct mmu_user_held held = mmu_user_read_lock(mmu_get_active_directory());
  bool r = user_write_resolvable(mmu_lookup_user_pte(&held, address));
  mmu_user_read_unlock(&held);
  return r;
}

bool mmu_check_fake_allocation(void *address, bool allocate) {
  // Before user_lock: the mapping list's lock is taken first, never after
  // it.
  struct task *task = get_current_task();
  bool user = allocate && task && mmu_is_user_range(address, 1);
  for (;;) {
    struct object *user_alloc = NULL;
    bool unlock = false;
    bool resolvable = user && user_write_resolvable_now(address);
    if (resolvable) {
      unlock = task_mappings_lock_for_fault(task->process);
      user_alloc = task_alloc_for_fault(task->process, address);
    }
    bool r = check_fake_allocation(address, allocate, user_alloc);
    if (unlock) {
      task_mappings_unlock(task->process);
    }
    if (user_alloc) {
      object_release(user_alloc);
    }
    // A fork can write-protect the page between the first look and the
    // second.
    if (r || resolvable || !user || !user_write_resolvable_now(address)) {
      return r;
    }
  }
}

// Under the process's mappings_lock too, so *pte holds still.
static bool break_shared_frame(const struct mmu_user_held *user, void *address,
                               volatile u64 *pte, struct object *alloc) {
  sa_assert_check(user->dir && user->write);
  u64 entry = *pte;
  paddr_t frame = entry & ~(u64)0xFFF;
  if (!frame_is_shared(frame) && frame_owner_move(frame, alloc)) {
    // An invlpg isn't needed here as the frame stays the same and only
    // gains write permission: a stale read-only entry can at most cause a
    // spurious fault, which the re-walk resolves.
    // This case is explicitly mentioned at Chapter 5, Section 5.5:
    // "Use of Cached Entries When Reporting a Page Fault Exception"
    // AMD64 Architecture Programmer's Manual
    // Volume 2: System Programming
    assert_not_writable_fake(entry | MMU_FLAG_RW);
    *pte = entry | MMU_FLAG_RW;
    return true;
  }
  paddr_t copy;
  if (!frame_alloc(&copy, 1, alloc)) {
    return false;
  }
  if (!copy_frame(copy, frame)) {
    frame_free(copy);
    return false;
  }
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

static bool check_fake_allocation(void *address, bool allocate,
                                  struct object *user_alloc) {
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
    bool broken = allocate && user_alloc && user_write_resolvable(a) &&
                  break_shared_frame(&user, address, ptr, user_alloc);
    user_write_unlock(&user);
    return broken;
  }

  if (!(flags & MMU_FLAG_FAKE_ALLOCATION)) {
    user_write_unlock(&user);
    return false;
  }

  if (!allocate) {
    user_write_unlock(&user);
    return true;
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
    // The fault stays unhandled, which page_fault() turns into SIGNAL_SEGV:
    // the limit refusing a program its next page is the policy working.
    user_write_unlock(&user);
    return false;
  }
  mod |= new_frame | MMU_FLAG_RW;
  assert_not_writable_fake(mod);
  // A sibling on another core may read the page the moment it is mapped,
  // so it is zeroed before, not through the new translation.
  if (get_current_task()->process->ever_multithreaded) {
    if (!mmu_zero_frames(&new_frame, 1)) {
      frame_free(new_frame);
      user_write_unlock(&user);
      return false;
    }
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
  if (!is_backed || !is_writable) {
    return false;
  }
  // This core may still cache the entry as read-only, and a ring-0 write
  // fault is a panic.
  vaddr_t page = (vaddr_t)address & ~(vaddr_t)0xFFF;
  __asm__ volatile("invlpg (%0)" : : "r"(page) : "memory");
  return true;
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
    // A shared frame is copied by the first write instead.
    paddr_t frame = pte & ~(u64)0xFFF;
    if (!(pte & MMU_FLAG_PRESENT) || !(pte & MMU_FLAG_USER) ||
        is_fake_allocation_frame(frame) ||
        (writable && !(pte & MMU_FLAG_SHARED) && frame_is_shared(frame))) {
      continue;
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
    if (!writable) {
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
                          u64 entry) {
  sa_assert_check(writer->dir && writer->write);
  struct PT *pt = pt_build(writer->dir, (vaddr_t)address);
  if (!pt) {
    return false;
  }
  u64 *pte = &pt->page[pt_index((vaddr_t)address)];
  sa_assert_check(!pte_claimed(*pte));
  pte_write(pte, entry);
  return true;
}

// Under `heap` for the kernel half, `writer` for the user half; the other is
// NULL.
static bool allocate_region(const struct mmu_heap_held *heap,
                            const struct mmu_user_held *writer, void *address,
                            size_t length, u64 flags, struct object *alloc) {
  if (0 == length) {
    return true;
  }
  // NOTE: This is a simple fix for ELF files having strange alignment.
  // This function is not intended to have it supplied non aligned
  // addresses.
  vaddr_t a = (vaddr_t)address;
  if (0 != a % PAGE_SIZE) {
    a &= ~(u64)0xFFF;
    length += PAGE_SIZE;
    address = (void *)a;
  }

  if (flags & MMU_FLAG_FAKE_ALLOCATION) {
    // Only a ring-3 fault backs a page.
    sa_assert_check(flags & MMU_FLAG_USER);
    sa_assert_check(flags & MMU_FLAG_RW);
    for (size_t i = 0x0; i < length; i += PAGE_SIZE) {
      u64 entry = fake_allocation_frame | (flags & MMU_FLAG_USER) |
                  MMU_FLAG_FAKE_ALLOCATION | MMU_FLAG_PRESENT;
      void *page = (void *)((vaddr_t)address + i);
      if (!(writer ? user_map_page(writer, page, entry)
                   : map_page(heap, page, entry))) {
        mmu_unmap_frames(address, i, true);
        return false;
      }
    }
    flush_tlb();
    return true;
  }

  // Round up: the loop below runs once per PAGE_SIZE chunk and so covers
  // a partial final page, which integer division here would not reserve a
  // frame for. One frame at a time rather than one contiguous run - the
  // region is mapped page by page, and a long run fails to fragmentation
  // long before memory is exhausted. Callers needing physical contiguity
  // use mmu_dma_alloc().
  for (size_t i = 0x0; i < length; i += PAGE_SIZE) {
    paddr_t frame;
    if (!frame_alloc(&frame, 1, alloc)) {
      mmu_unmap_frames(address, i, true);
      return false;
    }
    u64 entry = frame | flags | MMU_FLAG_PRESENT;
    void *page = (void *)((vaddr_t)address + i);
    if (!(writer ? user_map_page(writer, page, entry)
                 : map_page(heap, page, entry))) {
      // This frame is charged but reached no PTE, so mmu_unmap_frames()
      // below cannot find it - give it back by hand.
      frame_free(frame);
      mmu_unmap_frames(address, i, true);
      return false;
    }
  }
  total_region_allocation += length;
  return true;
}

// The kernel half under mmu_heap_lock, or quarantine_drain() can release the
// page table an entry is about to be written into.
bool mmu_allocate_region(void *address, size_t length, u64 flags,
                         struct object *alloc) {
  struct mmu_user_held writer;
  if (user_write_lock_range(address, length, &writer)) {
    bool ok = allocate_region(NULL, &writer, address, length, flags, alloc);
    user_write_unlock(&writer);
    return ok;
  }
  struct mmu_heap_held heap = mmu_heap_lock_acquire();
  bool ok = allocate_region(&heap, NULL, address, length, flags, alloc);
  mmu_heap_lock_release(&heap);
  return ok;
}

// Static BSS, not allocated: this runs before kmalloc_init(), and the
// kernel image is already mapped through PML4 index 511, which every
// address space shares - so it is reachable no matter whose directory
// this core happens to be on.
//
// The BSP only. It outlives boot as pid 0's kernel stack (task_init(),
// kernel/task.c); an AP keeps the ap_stacks[] entry its trampoline
// gave it until its first task_switch() and never needs a second one.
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
  struct PML4T *pml4t = safe_allocation(sizeof(struct PML4T), &physical);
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
  if ((flags & MMU_FLAG_USER) && frame_share(frame)) {
    pte_write(to, __atomic_and_fetch(from, ~MMU_FLAG_RW, __ATOMIC_RELAXED));
    return true;
  }

  paddr_t copy;
  if (!frame_alloc(&copy, 1, alloc)) {
    return false;
  }
  // Written before the copy, so mmu_fork_abort() finds the frame and gives
  // it back.
  pte_write(to, copy | flags);
  return copy_frame(copy, frame);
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
        to = pt_build(child, p);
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
        pt_meta_release(pt, sizeof(*pt));
      }
      pt_meta_release(pdt, sizeof(*pdt));
    }
    child->pml4t->physical[i] = 0;
    child->pml4t->pdpt[i] = NULL;
    pt_meta_release(pdpt, sizeof(*pdpt));
  }
  mmu_free_directory(child);
}

// TODO: Put this in a header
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
// An AP shares pid 0's directory until its first task_switch(). It has
// no use for one of its own: the only thing it touches is PML4 index
// 511, which every directory aliases by pointer anyway, and it is
// already running high-half on its ap_stacks[] entry (smp.c) by the
// time it gets here.
//
// cr3 is already orig_active_directory - enable_core() captured the
// BSP's own into trampoline_cr3 - so this only publishes the software
// record mmu_get_active_directory() reads. CR0.WP is the part that
// genuinely has to happen per core: without it a supervisor write to
// a read-only page does not fault, and one to an unbacked or shared user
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

int mmu_init(paddr_t multiboot_header) {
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
      va_reserve(&heap, (vaddr_t)PT_META_REGION_BASE, PT_META_REGION_BYTES) &&
      va_reserve(&heap, TEMP_REGION_BASE, TEMP_REGION_BYTES);
  mmu_heap_lock_release(&heap);
  sa_assert_check(reserved);

  vaddr_t addr = multiboot_header + KERNEL_VIRTUAL_BASE;
  frame_init((struct multiboot_tag *)(addr + 8));

  paddr_t image_end =
      align_up_int((vaddr_t)&_kernel_end - KERNEL_VIRTUAL_BASE, PAGE_SIZE);
  for (size_t i = 0; i < 512; i++) {
    vaddr_t pdpt_va = active_directory->pml4t->physical[i] + KERNEL_VIRTUAL_BASE;
    if (!(pdpt_va & MMU_FLAG_PRESENT)) {
      continue;
    }

    struct PDPT *pdpt = (struct PDPT *)(pdpt_va & ~(u64)0xFFF);
    active_directory->pml4t->pdpt[i] = pdpt;

    for (size_t j = 0; j < 512; j++) {
      paddr_t pdt_frame = pdpt->physical[j] & ~(u64)0xFFF;
      frame_mark_used(pdt_frame, pdt_frame + PAGE_SIZE);

      vaddr_t pdt_va = pdpt->physical[j] + KERNEL_VIRTUAL_BASE;
      if (!(pdt_va & MMU_FLAG_PRESENT)) {
        continue;
      }
      struct PDT *pdt = (struct PDT *)(pdt_va & ~(u64)0xFFF);
      pdpt->pdt[j] = pdt;
      for (size_t c = 0; c < 512; c++) {
        paddr_t pt_frame = pdt->physical[c] & ~(u64)0xFFF;
        frame_mark_used(pt_frame, pt_frame + PAGE_SIZE);

        vaddr_t pt_va = pdt->physical[c] + KERNEL_VIRTUAL_BASE;
        if (!(pt_va & MMU_FLAG_PRESENT)) {
          continue;
        }
        struct PT *pt = (struct PT *)(pt_va & ~(u64)0xFFF);
        pdt->pt[c] = pt;
        for (int k = 0; k < 512; k++) {
          if (i == 511) {
            break;
          }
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

  // FIXME: Shitty hack
  heap = mmu_heap_lock_acquire();
  for (size_t i = 0; i < 20; i++) {
    allocate_next_pt(&heap, (u8 *)heap_end + 0x1000 * 1024 * i);
  }
  mmu_heap_lock_release(&heap);

  // Here for the same reason as the loop above: the frame bitmap is
  // accurate and nothing else can be on this call stack yet. See
  // mmu_pt_meta_prewarm().
  mmu_pt_meta_prewarm(4);
  temp_init();

  mmu_enable_write_protection();
  frame_init_tables();

  paddr_t fake;
  if (!frame_alloc(&fake, 1, &kernel_allocator) || !mmu_zero_frames(&fake, 1)) {
    return 0;
  }
  frame_pin(fake);
  fake_allocation_frame = fake;

  flush_tlb();
  return 1;
}
