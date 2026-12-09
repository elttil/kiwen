// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <kheap.h>
#include <kprintf.h>
#include <lock.h>
#include <mmu.h>
#include <string.h>

// Size classes. A page divides exactly
// into every one of them except 160, whose 96-byte tail is the class's own
// and not a header's: nothing goes in a kheap page but objects.
static const u16 class_size[] = {16, 32, 64, 128, 160, 256, 1024};
#define KHEAP_CLASSES (sizeof(class_size) / sizeof(class_size[0]))

// Pages per extent. 512 is one page table's worth of address space, which
// is the whole reason extents exist: a randomly placed region per slab
// page would need a page table each, so 4KB of pt_meta would back 4KB of
// objects. At 512 it backs 2MB.
#define KHEAP_EXTENT_PAGES 512
#define KHEAP_EXTENT_BYTES ((size_t)KHEAP_EXTENT_PAGES * PAGE_SIZE)
// Every frame the frame bitmap can represent, so the region can never be
// what runs out first.
#define KHEAP_REGION_BYTES ((size_t)4 << 30)
#define KHEAP_MAX_EXTENTS (KHEAP_REGION_BYTES / KHEAP_EXTENT_BYTES)

// Widest class is 16 bytes, so 256 objects, so four words of bitmap.
#define KHEAP_BITMAP_WORDS 4

// Empty pages kept per class before one is handed back, against a
// workload oscillating across a page boundary. One, because 4 was
// measured and did not help: page churn is not what the per-allocator
// split costs.
#define KHEAP_EMPTY_CACHE 1

// One per carved page, living in its extent's table and never in the page
// itself - which is what lets a page hold nothing but objects and still be
// found from a pointer in one index. `owner` is the heap the page belongs
// to now, which changes when an allocator dies and donates it.
struct kslab {
  struct kslab *next;
  struct kheap *owner;
  void *page;
  u64 bitmap[KHEAP_BITMAP_WORDS];
  u16 object_size;
  u16 used;
};

// Shared by every heap. A page in here is charged to whichever allocator
// asked for it: the address space is common, the frames are not.
struct kheap_extent {
  void *base;
  struct kslab *slabs; // KHEAP_EXTENT_PAGES entries
  u64 carved[KHEAP_EXTENT_PAGES / 64];
  u64 carved_count;
};

// Three lists per class rather than one. A single list would have
// allocation scan from the head past every full page, so its cost would
// track how long the owner had been running - the wrong scaling for a heap
// meant to be lived in. `empty` is capped at KHEAP_EMPTY_CACHE.
struct kheap {
  struct kslab *partial[KHEAP_CLASSES];
  struct kslab *full[KHEAP_CLASSES];
  struct kslab *empty[KHEAP_CLASSES];
  u16 empty_count[KHEAP_CLASSES];
  struct object *alloc;
};

// Guards every structure above. Taken before mmu_heap_lock, which
// mmu_allocate_region() and mmu_alloc_kernel_with_guardpage() both take;
// nothing in mmu reaches back here.
static lock_t kheap_lock;

// One reservation for every extent there will ever be, so extent i is at
// region_base + i * KHEAP_EXTENT_BYTES and a pointer finds its extent by
// arithmetic. 0 until the first extent is made.
static vaddr_t region_base;
static struct kheap_extent *extents[KHEAP_MAX_EXTENTS];
static u64 extent_count;
static u64 carved_pages;

// kernel_allocator's. Static for the same reason it is: the first
// allocation in the system draws from it.
static struct kheap kernel_kheap = {.alloc = &kernel_allocator};

static bool class_of(size_t size, u64 *out) {
  for (u64 i = 0; i < KHEAP_CLASSES; i++) {
    if (size <= class_size[i]) {
      *out = i;
      return true;
    }
  }
  return false;
}

static inline void *page_at(struct kheap_extent *e, u64 idx) {
  return (void *)((vaddr_t)e->base + idx * PAGE_SIZE);
}

static inline u64 slab_capacity(const struct kslab *s) {
  return PAGE_SIZE / s->object_size;
}

static inline bool bit_test(const u64 *map, u64 i) {
  return 0 != (map[i / 64] & ((u64)1 << (i % 64)));
}

static inline void bit_set(u64 *map, u64 i) {
  map[i / 64] |= ((u64)1 << (i % 64));
}

static inline void bit_clear(u64 *map, u64 i) {
  map[i / 64] &= ~((u64)1 << (i % 64));
}

// kheap_lock held.
static struct kheap_extent *extent_new(void) {
  if (extent_count >= KHEAP_MAX_EXTENTS) {
    return NULL;
  }
  // Address space only, so an extent costs its page table and its slab
  // table and nothing else until a page is carved out of it. Aligned so an
  // extent is exactly one page table.
  if (!region_base) {
    void *base =
        mmu_reserve_random_virtual(KHEAP_REGION_BYTES, KHEAP_EXTENT_BYTES);
    if (!base) {
      return NULL;
    }
    region_base = (vaddr_t)base;
  }
  void *base = (void *)(region_base + extent_count * KHEAP_EXTENT_BYTES);

  // Both from the guard-paged tier, never from kheap itself: this runs with
  // kheap_lock held and routing back through kheap_alloc() would take it
  // again.
  struct kheap_extent *e = mmu_alloc_kernel_with_guardpage(
      sizeof(struct kheap_extent), &kernel_allocator);
  if (!e) {
    return NULL;
  }
  memset(e, 0, sizeof(*e));
  e->slabs = mmu_alloc_kernel_with_guardpage(
      KHEAP_EXTENT_PAGES * sizeof(struct kslab), &kernel_allocator);
  if (!e->slabs) {
    mmu_free_kernel_guardpage_allocation(e);
    return NULL;
  }
  memset(e->slabs, 0, KHEAP_EXTENT_PAGES * sizeof(struct kslab));
  e->base = base;
  extents[extent_count++] = e;
  return e;
}

// kheap_lock held. Takes one page out of any extent, maps it with frames
// charged to `h->alloc`, and makes it a slab of `object_size`.
static struct kslab *slab_new(struct kheap *h, u16 object_size) {
  struct kheap_extent *e = NULL;
  u64 idx = 0;
  for (u64 i = 0; i < extent_count; i++) {
    struct kheap_extent *candidate = extents[i];
    if (candidate->carved_count >= KHEAP_EXTENT_PAGES) {
      continue;
    }
    for (idx = 0; idx < KHEAP_EXTENT_PAGES; idx++) {
      // An uncarved page stays claimed until mmu lets its address go.
      if (!bit_test(candidate->carved, idx) &&
          !mmu_page_claimed(page_at(candidate, idx))) {
        e = candidate;
        break;
      }
    }
    if (e) {
      break;
    }
  }
  if (!e) {
    e = extent_new();
    if (!e) {
      return NULL;
    }
    idx = 0;
  }

  void *page = page_at(e, idx);
  // The one place a kheap page costs memory, and the only place an
  // allocator is named: the address space came from the extent, the frame
  // comes from and is charged to `h->alloc`.
  if (!mmu_allocate_region(page, PAGE_SIZE, MMU_FLAG_RW | MMU_FLAG_PRESENT,
                           h->alloc)) {
    return NULL;
  }
  bit_set(e->carved, idx);
  e->carved_count++;
  carved_pages++;

  struct kslab *s = &e->slabs[idx];
  memset(s, 0, sizeof(*s));
  s->object_size = object_size;
  s->owner = h;
  s->page = page;
  return s;
}

static struct kheap_extent *extent_of(const void *p, u64 *out_idx) {
  vaddr_t a = (vaddr_t)p;
  if (!region_base || a < region_base ||
      a >= region_base + extent_count * KHEAP_EXTENT_BYTES) {
    return NULL;
  }
  u64 offset = a - region_base;
  *out_idx = (offset % KHEAP_EXTENT_BYTES) / PAGE_SIZE;
  return extents[offset / KHEAP_EXTENT_BYTES];
}

static void list_push(struct kslab **list, struct kslab *s) {
  s->next = *list;
  *list = s;
}

static bool list_unlink(struct kslab **list, struct kslab *s) {
  for (struct kslab **pp = list; *pp; pp = &(*pp)->next) {
    if (*pp == s) {
      *pp = s->next;
      s->next = NULL;
      return true;
    }
  }
  return false;
}

// kheap_lock held. NULL only if a heap could not be created for `alloc`.
//
// A heap comes from the guard-paged tier rather than from kheap itself:
// this runs under kheap_lock, so kheap_alloc() here would take a
// non-reentrant lock twice. A whole page for ~200 bytes: 16 allocators'
// worth is 64KB.
// TODO: carve these from one shared page of heap storage instead.
static struct kheap *heap_for(struct object *alloc) {
  sa_assert_check(alloc);
  if (&kernel_allocator == alloc) {
    return &kernel_kheap;
  }
  struct kheap *h = alloc->as.allocator.kheap;
  if (h) {
    return h;
  }
  h = mmu_alloc_kernel_with_guardpage(sizeof(struct kheap), alloc);
  if (!h) {
    return NULL;
  }
  memset(h, 0, sizeof(*h));
  h->alloc = alloc;
  alloc->as.allocator.kheap = h;
  return h;
}

static void *heap_alloc(struct object *alloc, u64 c) {
  lock_acquire(&kheap_lock);
  struct kheap *h = heap_for(alloc);
  if (!h) {
    lock_release(&kheap_lock);
    return NULL;
  }

  // Partial first, so a page donated half-empty by a dead allocator is
  // refilled before a fresh one is carved.
  struct kslab *s = h->partial[c];
  if (!s) {
    s = h->empty[c];
    if (s) {
      h->empty[c] = s->next;
      s->next = NULL;
      h->empty_count[c]--;
    } else {
      s = slab_new(h, class_size[c]);
    }
    if (!s) {
      lock_release(&kheap_lock);
      return NULL;
    }
    list_push(&h->partial[c], s);
  }

  u64 capacity = slab_capacity(s);
  u64 slot = capacity;
  for (u64 w = 0; w * 64 < capacity; w++) {
    u64 open = ~s->bitmap[w];
    if (open) {
      slot = w * 64 + (u64)__builtin_ctzll(open);
      break;
    }
  }
  sa_assert_check(slot < capacity);
  bit_set(s->bitmap, slot);
  s->used++;
  if (s->used == capacity) {
    bool was_partial = list_unlink(&h->partial[c], s);
    sa_assert_check(was_partial);
    list_push(&h->full[c], s);
  }

  void *p = (void *)((vaddr_t)s->page + slot * s->object_size);
  lock_release(&kheap_lock);
  return p;
}

bool kheap_owns(void *p) {
  lock_acquire(&kheap_lock);
  u64 idx;
  bool owned = (NULL != extent_of(p, &idx));
  lock_release(&kheap_lock);
  return owned;
}

size_t kheap_object_size(void *p) {
  lock_acquire(&kheap_lock);
  u64 idx;
  struct kheap_extent *e = extent_of(p, &idx);
  sa_assert_check(e);
  size_t size = e->slabs[idx].object_size;
  lock_release(&kheap_lock);
  return size;
}

// kheap_lock held. Gives up the page `s` describes, for the caller to unmap
// once the lock is dropped.
static void *slab_forget(struct kheap_extent *e, u64 idx, struct kslab *s) {
  void *page = s->page;
  memset(s, 0, sizeof(*s));
  bit_clear(e->carved, idx);
  e->carved_count--;
  carved_pages--;
  return page;
}

void *kheap_alloc(struct object *alloc, size_t size) {
  u64 c;
  if (!class_of(size, &c)) {
    return NULL; // the caller's own large tier
  }
  return heap_alloc(alloc, c);
}

void kheap_free(void *p) {
  lock_acquire(&kheap_lock);
  u64 idx;
  struct kheap_extent *e = extent_of(p, &idx);
  sa_assert_check(e);
  struct kslab *s = &e->slabs[idx];
  sa_assert_check(0 != s->object_size);

  u64 offset = (vaddr_t)p - (vaddr_t)s->page;
  sa_assert_check(0 == offset % s->object_size);
  u64 slot = offset / s->object_size;
  sa_assert_check(slot < slab_capacity(s));
  // A double free stops here rather than handing the same object out
  // twice, which is what a free list threaded through the objects would
  // have done instead.
  sa_assert_check(bit_test(s->bitmap, slot));

  u64 c;
  bool known_class = class_of(s->object_size, &c);
  sa_assert_check(known_class);
  struct kheap *h = s->owner;
  bool was_full = (s->used == slab_capacity(s));
  bit_clear(s->bitmap, slot);
  s->used--;
  memset(p, 0x41, s->object_size);

  if (was_full) {
    bool was_listed = list_unlink(&h->full[c], s);
    sa_assert_check(was_listed);
    list_push(&h->partial[c], s);
  }
  if (0 == s->used) {
    bool was_listed = list_unlink(&h->partial[c], s);
    sa_assert_check(was_listed);
    if (h->empty_count[c] >= KHEAP_EMPTY_CACHE) {
      // Beyond the cache the page goes back, or a long-lived heap -
      // init's, which outlives every process - keeps every dead
      // allocator's half-used pages for good. The credit lands on whoever
      // the frame owner table says owns the frame, which after a donation
      // is the parent.
      void *page = slab_forget(e, idx, s);
      lock_release(&kheap_lock);
      UNUSED(mmu_unmap_frames(page, PAGE_SIZE, true));
      return;
    }
    list_push(&h->empty[c], s);
    h->empty_count[c]++;
  }
  lock_release(&kheap_lock);
}

// kheap_lock held. Unlists and gives up one page of `d` holding no objects,
// or returns NULL if there is none.
static void *unused_page_take(struct kheap *d) {
  for (u64 c = 0; c < KHEAP_CLASSES; c++) {
    struct kslab **lists[2] = {&d->empty[c], &d->partial[c]};
    for (int which = 0; which < 2; which++) {
      struct kslab *s = *lists[which];
      while (s && 0 != s->used) {
        s = s->next;
      }
      if (!s) {
        continue;
      }
      bool was_listed = list_unlink(lists[which], s);
      sa_assert_check(was_listed);
      if (0 == which) {
        d->empty_count[c]--;
      }
      u64 idx;
      struct kheap_extent *e = extent_of(s->page, &idx);
      sa_assert_check(e);
      return slab_forget(e, idx, s);
    }
  }
  return NULL;
}

void kheap_donate(struct object *dying, struct object *parent) {
  struct kheap *d = dying->as.allocator.kheap;
  if (!d) {
    return;
  }
  // Freed, not donated: the parent may never allocate from their class.
  for (;;) {
    lock_acquire(&kheap_lock);
    void *page = unused_page_take(d);
    lock_release(&kheap_lock);
    if (!page) {
      break;
    }
    UNUSED(mmu_unmap_frames(page, PAGE_SIZE, true));
  }

  lock_acquire(&kheap_lock);
  struct kheap *h = heap_for(parent);
  if (!h) {
    h = &kernel_kheap;
  }
  for (u64 c = 0; c < KHEAP_CLASSES; c++) {
    struct kslab **from[3] = {&d->partial[c], &d->full[c], &d->empty[c]};
    // One emptied since the loop above joins the parent's partial list
    // rather than its empty cache, which is sized for churn and not for
    // inheritance.
    struct kslab **to[3] = {&h->partial[c], &h->full[c], &h->partial[c]};
    for (int which = 0; which < 3; which++) {
      struct kslab *s = *from[which];
      *from[which] = NULL;
      while (s) {
        struct kslab *next = s->next;
        // The walk is for this: kheap_free() reads s->owner to decide
        // whose lists a page moves between.
        s->owner = h;
        list_push(to[which], s);
        s = next;
      }
    }
    d->empty_count[c] = 0;
  }
  dying->as.allocator.kheap = NULL;
  lock_release(&kheap_lock);
  mmu_free_kernel_guardpage_allocation(d);
}

void kheap_stats(u64 *out_pages, u64 *out_extents) {
  lock_acquire(&kheap_lock);
  ASSIGN_PTR(out_pages, carved_pages);
  ASSIGN_PTR(out_extents, extent_count);
  lock_release(&kheap_lock);
}
