// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <error.h>
#include <frame.h>
#include <kprintf.h>
#include <mmu.h>
#include <multiboot2.h>
#include <panic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// What frame_init() can use before ksbrk() works: frames below 4GB.
#define BOOT_FRAME_WORDS (4096 * 4)

static lock_t frame_lock;

// Proof of frame_lock. Passed by pointer: a copy would still read live after
// the release.
struct frame_held {
  bool live;
};

static struct frame_held frame_lock_acquire(void) {
  lock_acquire(&frame_lock);
  return (struct frame_held){.live = true};
}

static void frame_lock_release(struct frame_held *held) {
  sa_assert_check(held->live);
  held->live = false;
  lock_release(&frame_lock);
}

static u64 frames_boot[BOOT_FRAME_WORDS];
static u64 *frame_bitmap = frames_boot;
static size_t num_frame_words = BOOT_FRAME_WORDS;

// frame_bitmap[] word index frame_scan_take() resumes its search from.
static size_t frame_scan_cursor = 0;

// Available RAM, in frames - not frame_bitmap[]'s capacity, which counts
// every hole below the top of RAM.
static u64 real_total_frames = 0;
// One past the highest frame frame_init() freed, which is what frame_owner_id[]
// is indexed by - not real_total_frames, which holes make smaller.
static u64 available_frame_limit = 0;
u64 frame_count_total(void) {
  return real_total_frames;
}

// Frames not handed out, maintained on each transition rather than
// rescanned, since count_free_frames() is a full walk of the bitmap.
static u64 frames_free = 0;

static paddr_t pinned_frame;

static inline bool frame_is_pinned(paddr_t frame) {
  return pinned_frame == frame;
}

void frame_pin(paddr_t frame) {
  sa_assert_check(!pinned_frame);
  pinned_frame = frame;
}

// A reserve's frames leave frame_bitmap[] at its mint and come back when it
// dies, so nothing else can reach them while it lives. What the object
// carries is one contiguous run and a bit per frame of it, and the helpers
// below hand out of that run.
//
// frame_lock guards every reserve bitmap as well as frame_bitmap[] itself:
// every path that touches a reserve already holds it, and a lock of its own
// would be a new ordering edge.
static inline u64 reserve_words(u64 frames) {
  return (frames + 63) / 64;
}

static inline bool reserve_holds(const struct object *alloc) {
  return alloc && alloc->as.allocator.reserve_bits;
}

static inline bool reserve_bit(const struct object *alloc, u64 i) {
  return 0 != (alloc->as.allocator.reserve_bits[i / 64] & ((u64)1 << (i % 64)));
}

// Whether `address` is one of the frames `alloc` reserved, which is what
// decides where a free goes.
static bool reserve_owns(const struct object *alloc, paddr_t address) {
  if (!reserve_holds(alloc)) {
    return false;
  }
  paddr_t base = alloc->as.allocator.reserve_base;
  return address >= base &&
         address < base + alloc->as.allocator.reserve_frames * PAGE_SIZE;
}

// First fit over the reserve's own bitmap. A run has to be contiguous here
// too, so a reserve can refuse a draw it has the frames for.
static bool reserve_take(const struct frame_held *held, struct object *alloc,
                         u64 count, paddr_t *out) {
  sa_assert_check(held->live);
  u64 total = alloc->as.allocator.reserve_frames;
  u64 *bits = alloc->as.allocator.reserve_bits;
  u64 run = 0;
  for (u64 i = 0; i < total; i++) {
    if (0 == i % 64 && ~(u64)0 == bits[i / 64]) {
      run = 0;
      i += 63;
      continue;
    }
    if (reserve_bit(alloc, i)) {
      run = 0;
      continue;
    }
    if (++run < count) {
      continue;
    }
    u64 first = i + 1 - count;
    for (u64 j = first; j <= i; j++) {
      bits[j / 64] |= ((u64)1 << (j % 64));
    }
    *out = alloc->as.allocator.reserve_base + first * PAGE_SIZE;
    return true;
  }
  return false;
}

static void reserve_give(struct object *alloc, paddr_t address) {
  u64 i = (address - alloc->as.allocator.reserve_base) / PAGE_SIZE;
  alloc->as.allocator.reserve_bits[i / 64] &= ~((u64)1 << (i % 64));
}

// Who paid for each frame, so the free path can credit without being told.
// Two arrays, both sized once at boot to the machine's real frame count:
//
//   frame_owner_id[frame]  -> slot index, 0 meaning nobody
//   frame_owners[slot]     -> the allocator, and how many frames name it
//
// One slot per frame is what makes the slot space impossible to exhaust
// rather than merely checked: a slot lives only while a frame names it, so
// slots can never run short while frames remain. 28 bytes per 4096-byte
// frame, 0.68% of the machine.
//
// A slot holds no reference on its allocator. Every slot naming one is on
// that allocator's list, headed by its owner_id, and its release repoints
// the whole list before the object is freed.
#define FRAME_OWNER_NOBODY ((u64)0)

struct frame_owner {
  struct object *alloc;
  u32 frames;
  // The allocator's other slots. On a free slot `next` is the free list.
  u32 next;
  u32 prev;
};

static u32 *frame_owner_id;
static struct frame_owner *frame_owners;
static u64 frame_owner_slots;
// Slot 0 is reserved for "nobody", which is what a zeroed id array already
// reads as - so every frame taken before this table exists is correctly
// unowned rather than wrongly attributed.
static u64 frame_owner_next_unused = 1;
static u64 frame_owner_free_head = 0;

// Page-table entries naming each frame beyond the first, indexed like
// frame_owner_id[]. Fork aliases a private frame instead of copying it.
static u32 *frame_sharers;

// Must run with frame_lock held: every mutation of either array does.
static u64 frame_owner_slot_claim(struct object *alloc) {
  u64 id;
  if (frame_owner_free_head) {
    id = frame_owner_free_head;
    frame_owner_free_head = frame_owners[id].next;
  } else if (frame_owner_next_unused < frame_owner_slots) {
    id = frame_owner_next_unused++;
  } else {
    return FRAME_OWNER_NOBODY;
  }
  u64 head = alloc->as.allocator.owner_id;
  frame_owners[id].alloc = alloc;
  frame_owners[id].frames = 0;
  frame_owners[id].prev = 0;
  frame_owners[id].next = (u32)head;
  if (FRAME_OWNER_NOBODY != head) {
    frame_owners[head].prev = (u32)id;
  }
  alloc->as.allocator.owner_id = id;
  return id;
}

static void frame_owner_slot_free(u64 id) {
  struct frame_owner *slot = &frame_owners[id];
  if (slot->prev) {
    frame_owners[slot->prev].next = slot->next;
  } else {
    slot->alloc->as.allocator.owner_id = slot->next;
  }
  if (slot->next) {
    frame_owners[slot->next].prev = slot->prev;
  }
  slot->alloc = NULL;
  slot->frames = 0;
  slot->prev = 0;
  slot->next = (u32)frame_owner_free_head;
  frame_owner_free_head = id;
}

static inline u64 frame_index(paddr_t address) {
  return address / PAGE_SIZE;
}

// Hands every slot naming `dying` to `heir`. Runs from the dying object's
// own release, before it is freed, so no slot ever names freed memory.
void frame_owner_retarget(struct object *dying, struct object *heir) {
  sa_assert_check(heir);
  struct frame_held held = frame_lock_acquire();
  u64 head = dying->as.allocator.owner_id;
  if (FRAME_OWNER_NOBODY != head) {
    u64 tail = head;
    for (u64 id = head; FRAME_OWNER_NOBODY != id; id = frame_owners[id].next) {
      frame_owners[id].alloc = heir;
      tail = id;
    }
    u64 rest = heir->as.allocator.owner_id;
    frame_owners[tail].next = (u32)rest;
    if (FRAME_OWNER_NOBODY != rest) {
      frame_owners[rest].prev = (u32)tail;
    }
    heir->as.allocator.owner_id = head;
    dying->as.allocator.owner_id = FRAME_OWNER_NOBODY;
  }
  frame_lock_release(&held);
}

u64 frame_owner_bytes(void) {
  return frame_owner_slots * (sizeof(u32) + sizeof(struct frame_owner));
}

// Stamps `count` frames from `start` as owned by `alloc`, into whichever of
// its slots heads the list. frame_lock held.
static void frame_owner_stamp(paddr_t start, u64 count, struct object *alloc) {
  // Frames taken before frame_owner_init() stay nobody's.
  if (!frame_owner_id) {
    return;
  }
  sa_assert_check(alloc);
  u64 base = frame_index(start);
  sa_assert_check(base + count <= frame_owner_slots);
  u64 id = alloc->as.allocator.owner_id;
  if (FRAME_OWNER_NOBODY == id) {
    id = frame_owner_slot_claim(alloc);
    sa_assert_check(FRAME_OWNER_NOBODY != id);
  }
  for (u64 i = 0; i < count; i++) {
    frame_owner_id[base + i] = (u32)id;
  }
  frame_owners[id].frames += (u32)count;
}

// Takes one frame out of the table and reports who is owed it, or NULL.
// frame_lock held, and the answer is only good while it is.
static struct object *frame_owner_take(paddr_t address) {
  // Frames taken before frame_owner_init() are nobody's.
  if (!frame_owner_id) {
    return NULL;
  }
  u64 index = frame_index(address);
  if (index >= frame_owner_slots) {
    return NULL;
  }
  u64 id = frame_owner_id[index];
  if (FRAME_OWNER_NOBODY == id) {
    return NULL;
  }
  frame_owner_id[index] = 0;
  struct object *alloc = frame_owners[id].alloc;
  sa_assert_check(frame_owners[id].frames > 0);
  frame_owners[id].frames--;
  if (0 == frame_owners[id].frames) {
    frame_owner_slot_free(id);
  }
  return alloc;
}

// __builtin_popcountll() is a libgcc call without -mpopcnt.
static u64 popcount64(u64 x) {
  x = x - ((x >> 1) & 0x5555555555555555ULL);
  x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
  x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
  return (x * 0x0101010101010101ULL) >> 56;
}

// The bits of frame_bitmap[index] a free must never clear.
static u64 unfreeable_bits(u64 index) {
  u64 bits = 0;
  u64 pinned = pinned_frame / PAGE_SIZE;
  if (pinned / 64 == index) {
    bits |= (u64)1 << (pinned % 64);
  }
  return bits;
}

static u64 frames_end(u64 first, u64 count) {
  u64 end;
  if (__builtin_add_overflow(first, count, &end)) {
    panic("frame range %lu+%lu wraps", first, count);
  }
  if (end > num_frame_words * 64) {
    panic("frames %lu..%lu are past the bitmap's %lu", first, end,
          num_frame_words * 64);
  }
  return end;
}

// The bits of frame_bitmap[a / 64] from frame `a` to `end` or the word's end,
// and in `n` how many that is.
static u64 word_mask(u64 a, u64 end, u64 *n) {
  u64 offset = a % 64;
  *n = (end - a < 64 - offset) ? end - a : 64 - offset;
  return (64 == *n ? ~(u64)0 : ((u64)1 << *n) - 1) << offset;
}

static void frames_mark_used(const struct frame_held *held, paddr_t address,
                             u64 count) {
  sa_assert_check(held->live);
  u64 a = frame_index(address);
  u64 end = frames_end(a, count);
  while (a < end) {
    u64 n;
    u64 mask = word_mask(a, end, &n);
    u64 index = a / 64;
    u64 taken = popcount64(mask & ~frame_bitmap[index]);
    sa_assert_check(taken <= frames_free);
    frames_free -= taken;
    frame_bitmap[index] |= mask;
    a += n;
  }
}

// Frees without crediting anyone: the frames carry no owner.
static void frames_mark_free(const struct frame_held *held, paddr_t address,
                             u64 count) {
  sa_assert_check(held->live);
  u64 a = frame_index(address);
  u64 end = frames_end(a, count);
  while (a < end) {
    u64 n;
    u64 mask = word_mask(a, end, &n) & ~unfreeable_bits(a / 64);
    u64 index = a / 64;
    frames_free += popcount64(mask & frame_bitmap[index]);
    frame_bitmap[index] &= ~mask;
    a += n;
  }
}

// Gives the frame's owner back what it was charged, in the same critical
// section that frees it.
static void frame_free_crediting(const struct frame_held *held,
                                 paddr_t address) {
  sa_assert_check(held->live);
  u64 frame = frame_index(address);
  if (frame >= num_frame_words * 64) {
    panic("frame %lx is past the bitmap", address);
  }
  u64 index = frame / 64;
  u64 bit = (u64)1 << (frame % 64);
  if (unfreeable_bits(index) & bit) {
    return;
  }
  struct object *owed = frame_owner_take(address);
  // Back to the reserve, not to frame_bitmap[], whose bit stays set while the
  // reserve holds the frame - so each frame must be freed exactly once.
  if (reserve_owns(owed, address)) {
    reserve_give(owed, address);
  } else {
    if (frame_bitmap[index] & bit) {
      frames_free++;
    }
    frame_bitmap[index] &= ~bit;
  }
  if (owed) {
    alloc_credit_frames(owed, 1);
  }
}

// Drops one hold on `frame`. True when it was the last, and the frame is
// the caller's to free.
static bool frame_drop_hold(paddr_t frame) {
  if (frame_is_pinned(frame)) {
    return false;
  }
  u64 index = frame_index(frame);
  if (frame_sharers && index < frame_owner_slots) {
    u32 *n = &frame_sharers[index];
    u32 seen = __atomic_load_n(n, __ATOMIC_ACQUIRE);
    while (seen > 0) {
      if (__atomic_compare_exchange_n(n, &seen, seen - 1, false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return false;
      }
    }
  }
  return true;
}

void frame_free(paddr_t frame) {
  if (!frame_drop_hold(frame)) {
    return;
  }
  struct frame_held held = frame_lock_acquire();
  frame_free_crediting(&held, frame);
  frame_lock_release(&held);
}

// False when the table does not cover `frame`, which then cannot be shared.
bool frame_share(paddr_t frame) {
  u64 index = frame_index(frame);
  if (!frame_sharers || index >= frame_owner_slots || frame_is_pinned(frame)) {
    return false;
  }
  __atomic_fetch_add(&frame_sharers[index], 1, __ATOMIC_ACQ_REL);
  return true;
}

bool frame_is_shared(paddr_t frame) {
  u64 index = frame_index(frame);
  if (!frame_sharers) {
    return false;
  }
  if (index >= frame_owner_slots) {
    return false;
  }
  return 0 != __atomic_load_n(&frame_sharers[index], __ATOMIC_ACQUIRE);
}

// A reserve's frame goes back to its run when freed, so it never moves.
bool frame_owner_move(paddr_t frame, struct object *alloc) {
  u64 index = frame_index(frame);
  if (index >= frame_owner_slots) {
    return false;
  }
  struct frame_held held = frame_lock_acquire();
  u64 id = frame_owner_id[index];
  struct object *was = FRAME_OWNER_NOBODY == id ? NULL : frame_owners[id].alloc;
  if (was == alloc) {
    frame_lock_release(&held);
    return true;
  }

  if (reserve_holds(alloc)) {
    frame_lock_release(&held);
    return false;
  }

  if (was) {
    if (reserve_owns(was, frame)) {
      frame_lock_release(&held);
      return false;
    }
  }

  if (!alloc_charge_frames(alloc, 1)) {
    frame_lock_release(&held);
    return false;
  }

  UNUSED(frame_owner_take(frame));
  if (was) {
    alloc_credit_frames(was, 1);
  }
  frame_owner_stamp(frame, 1, alloc);
  frame_lock_release(&held);
  return true;
}

static u64 count_free_frames(void) {
  u64 count = 0;
  for (size_t i = 0; i < num_frame_words; i++) {
    count += 64 - popcount64(frame_bitmap[i]);
  }
  return count;
}

u64 frame_count_free(void) {
  return __atomic_load_n(&frames_free, __ATOMIC_RELAXED);
}

// A run of `count` free frames out of frame_bitmap[], marked used.
//
// Next fit: resume where the last allocation landed, then wrap. Pass 1
// rescans from 0 so a run below the cursor is found rather than reported as
// exhaustion. A run never spans the end of the bitmap, so `left` restarts
// per pass.
static bool frame_scan_take(const struct frame_held *held, u64 count,
                            paddr_t *out) {
  sa_assert_check(held->live);
  for (int pass = 0; pass < 2; pass++) {
    size_t start = (0 == pass) ? frame_scan_cursor : 0;
    u64 left = count;
    paddr_t rc = 0;
    for (size_t i = start; i < num_frame_words; i++) {
      u64 taken = frame_bitmap[i];
      if (~((u64)0) == taken) {
        left = count;
        continue;
      }

      for (size_t j = 0; j < 64; j++) {
        if (taken & ((u64)1 << j)) {
          left = count;
          continue;
        }
        if (left == count) {
          rc = (i * 64 + j) * 0x1000;
        }
        left--;

        if (0 == left) {
          sa_assert_check(rc != 0);
          frames_mark_used(held, rc, count);
          frame_scan_cursor = i;
          *out = rc;
          return true;
        }
      }
    }
  }
  return false;
}

// A run of `count` out of the pool `alloc` draws on: a reserve hands out of
// the run it already holds, everything else scans frame_bitmap[].
static bool take_run(const struct frame_held *held, struct object *alloc,
                     u64 count, paddr_t *out) {
  if (reserve_holds(alloc)) {
    return reserve_take(held, alloc, count, out);
  }
  return frame_scan_take(held, count, out);
}

bool frame_alloc(paddr_t *frames, u64 count, struct object *alloc) {
  sa_assert_check(alloc);
  struct frame_held held = frame_lock_acquire();
  if (!alloc_charge_frames(alloc, count)) {
    frame_lock_release(&held);
    return false;
  }
  u64 got = 0;
  for (; got < count; got++) {
    paddr_t frame;
    if (!take_run(&held, alloc, 1, &frame)) {
      break;
    }
    frame_owner_stamp(frame, 1, alloc);
    frames[got] = frame;
  }
  if (got < count) {
    alloc_credit_frames(alloc, count - got);
  }
  if (got == count) {
    frame_lock_release(&held);
    return true;
  }
  for (u64 i = 0; i < got; i++) {
    frame_free_crediting(&held, frames[i]);
  }
  frame_lock_release(&held);
  kprintf("frame_alloc: %lu frames wanted (free=%lu/%lu)\n", count,
          frame_count_free(), (u64)num_frame_words * 64);
  return false;
}

bool frame_alloc_contiguous(u64 count, struct object *alloc, paddr_t *out) {
  sa_assert_check(0 != count);
  sa_assert_check(alloc);
  struct frame_held held = frame_lock_acquire();
  if (!alloc_charge_frames(alloc, count)) {
    frame_lock_release(&held);
    return false;
  }
  bool reserved = reserve_holds(alloc);
  u64 reserve_frames = reserved ? alloc->as.allocator.reserve_frames : 0;
  paddr_t run;
  if (!take_run(&held, alloc, count, &run)) {
    alloc_credit_frames(alloc, count);
    frame_lock_release(&held);
    if (reserved) {
      kprintf("frame_alloc_contiguous: no run of %lu frames in a reserve of "
              "%lu\n",
              count, reserve_frames);
    } else {
      kprintf("frame_alloc_contiguous: no run of %lu frames (free=%lu/%lu)\n",
              count, frame_count_free(), (u64)num_frame_words * 64);
    }
    return false;
  }
  frame_owner_stamp(run, count, alloc);
  frame_lock_release(&held);
  *out = run;
  return true;
}

// Takes the run a reserve is, which is the whole of what ALLOC_TIER_RESERVED
// means: out of `parent`'s own run when it has one, so a sub-mint's frames
// stay inside the frames its parent holds, and out of frame_bitmap[] otherwise.
//
// Nothing is stamped in the owner table here. These frames are not handed
// out to anything yet, so the honest answer to who holds each one is the
// reserve's own bitmap, and frame_alloc() stamps as it hands them out.
bool frame_reserve_acquire(struct object *reserve, struct object *parent,
                           u64 frames) {
  if (0 == frames || frames > ALLOC_MAX_RESERVE_FRAMES) {
    return false;
  }
  // Ahead of frame_lock, which kmalloc's own growth path reaches through
  // frame_alloc().
  u64 *bits = kcalloc_from(parent, reserve_words(frames), sizeof(u64));
  if (!bits) {
    return false;
  }
  struct frame_held held = frame_lock_acquire();
  paddr_t base;
  if (!take_run(&held, parent, frames, &base)) {
    frame_lock_release(&held);
    kfree(bits);
    kprintf("reserve: no contiguous run of %lu frames (free=%lu)\n", frames,
            frame_count_free());
    return false;
  }
  reserve->as.allocator.reserve_base = base;
  reserve->as.allocator.reserve_bits = bits;
  reserve->as.allocator.reserve_frames = frames;
  frame_lock_release(&held);
  return true;
}

u64 *frame_reserve_release(struct object *reserve, struct object *parent) {
  struct frame_held held = frame_lock_acquire();
  u64 *bits = reserve->as.allocator.reserve_bits;
  if (!bits) {
    frame_lock_release(&held);
    return NULL;
  }
  paddr_t base = reserve->as.allocator.reserve_base;
  u64 total = reserve->as.allocator.reserve_frames;
  bool to_parent = reserve_holds(parent);
  for (u64 i = 0; i < total; i++) {
    // A frame still handed out is still mapped, and its owner slot - which
    // frame_owner_retarget() has already pointed at `parent` - is what
    // frees it. Under a reserved parent that slot finds the frame inside
    // the parent's own run, where the sub-mint already marked it taken, so
    // only the idle frames are this loop's to move.
    if (reserve_bit(reserve, i)) {
      continue;
    }
    paddr_t frame = base + i * PAGE_SIZE;
    if (to_parent) {
      reserve_give(parent, frame);
    } else {
      frames_mark_free(&held, frame, 1);
    }
  }
  reserve->as.allocator.reserve_base = 0;
  reserve->as.allocator.reserve_bits = NULL;
  reserve->as.allocator.reserve_frames = 0;
  frame_lock_release(&held);
  return bits;
}

static u64 region_frames(paddr_t first, paddr_t end) {
  return (align_up_int(end, PAGE_SIZE) - first) / PAGE_SIZE;
}

void frame_mark_used(paddr_t start, paddr_t end) {
  paddr_t first = start & ~(paddr_t)(PAGE_SIZE - 1);
  struct frame_held held = frame_lock_acquire();
  frames_mark_used(&held, first, region_frames(first, end));
  frame_lock_release(&held);
}

static void frame_mark_free(paddr_t start, paddr_t end) {
  paddr_t first = start & ~(paddr_t)(PAGE_SIZE - 1);
  struct frame_held held = frame_lock_acquire();
  frames_mark_free(&held, first, region_frames(first, end));
  frame_lock_release(&held);
}

// Frees every available page in [from, to) and returns where available
// RAM ends, whether or not that is past `to`.
static u64 free_available_ram(struct multiboot_tag *tags, u64 from, u64 to) {
  u64 ram_end = 0;
  for (struct multiboot_tag *tag = tags; tag->type != MULTIBOOT_TAG_TYPE_END;
       tag = (struct multiboot_tag *)((multiboot_uint8_t *)tag +
                                      ((tag->size + 7) & ~7u))) {
    if (tag->type != MULTIBOOT_TAG_TYPE_MMAP) {
      continue;
    }

    struct multiboot_tag_mmap *m = (struct multiboot_tag_mmap *)tag;

    // FIXME: WARNING: Check if it actually should be m->size/m->entry_size
    // It could cause a lot of bugs if this is incorrect.
    unsigned int entries_count =
        (unsigned int)((m->size - sizeof(struct multiboot_tag_mmap)) /
                       m->entry_size);
    for (u32 i = 0; i < entries_count; i++) {
      multiboot_memory_map_t *entry = &m->entries[i];
      if (MULTIBOOT_MEMORY_AVAILABLE != entry->type) {
        continue;
      }
      sa_assert_check(0 == entry->zero);
      u64 start = align_up_int(entry->addr, PAGE_SIZE);
      u64 end = (entry->addr + entry->len) & ~(u64)(PAGE_SIZE - 1);
      if (end > ram_end) {
        ram_end = end;
      }
      if (start < from) {
        start = from;
      }
      if (end > to) {
        end = to;
      }
      if (start >= end) {
        continue;
      }
      frame_mark_free(start, end);
      real_total_frames += (end - start) / PAGE_SIZE;
      if (end / PAGE_SIZE > available_frame_limit) {
        available_frame_limit = end / PAGE_SIZE;
      }
    }
  }
  return ram_end;
}

// Every usable-RAM range in the boot memory map, for
// frame_range_overlaps_ram(). Past MAX_RAM_RANGES the answer is always yes.
#define MAX_RAM_RANGES 64
static struct {
  u64 start, end;
} ram_ranges[MAX_RAM_RANGES];
static size_t num_ram_ranges;
static bool ram_ranges_overflowed;

static void record_ram_ranges(struct multiboot_tag *tags) {
  for (struct multiboot_tag *tag = tags; tag->type != MULTIBOOT_TAG_TYPE_END;
       tag = (struct multiboot_tag *)((multiboot_uint8_t *)tag +
                                      ((tag->size + 7) & ~7u))) {
    if (tag->type != MULTIBOOT_TAG_TYPE_MMAP) {
      continue;
    }
    struct multiboot_tag_mmap *m = (struct multiboot_tag_mmap *)tag;
    unsigned int entries_count =
        (unsigned int)((m->size - sizeof(struct multiboot_tag_mmap)) /
                       m->entry_size);
    for (u32 i = 0; i < entries_count; i++) {
      multiboot_memory_map_t *entry = &m->entries[i];
      if (MULTIBOOT_MEMORY_AVAILABLE != entry->type || 0 == entry->len) {
        continue;
      }
      if (num_ram_ranges >= MAX_RAM_RANGES) {
        ram_ranges_overflowed = true;
        continue;
      }
      ram_ranges[num_ram_ranges].start = entry->addr;
      ram_ranges[num_ram_ranges].end = entry->addr + entry->len;
      num_ram_ranges++;
    }
  }
}

bool frame_range_overlaps_ram(paddr_t start, u64 length) {
  if (ram_ranges_overflowed || start + length < start) {
    return true;
  }
  for (size_t i = 0; i < num_ram_ranges; i++) {
    if (start < ram_ranges[i].end && start + length > ram_ranges[i].start) {
      return true;
    }
  }
  return false;
}

static void reserve_modules(struct multiboot_tag *tags) {
  for (struct multiboot_tag *tag = tags; tag->type != MULTIBOOT_TAG_TYPE_END;
       tag = (struct multiboot_tag *)((multiboot_uint8_t *)tag +
                                      ((tag->size + 7) & ~7u))) {
    if (tag->type == MULTIBOOT_TAG_TYPE_MODULE) {
      struct multiboot_tag_module *module = (struct multiboot_tag_module *)tag;
      frame_mark_used(module->mod_start, module->mod_end);
    }
  }
}

static void frames_grow(struct multiboot_tag *tags, u64 ram_end) {
  u64 words = align_up_int(ram_end / PAGE_SIZE, 64) / 64;
  if (words <= num_frame_words) {
    return;
  }
  u64 *grown = ksbrk(words * sizeof(u64), &kernel_allocator);
  if (!grown) {
    kprintf("frame bitmap: no room for %lu words, RAM above 4GB unused\n",
            (unsigned long)words);
    return;
  }
  struct frame_held held = frame_lock_acquire();
  memcpy(grown, frame_bitmap, num_frame_words * sizeof(u64));
  memset(grown + num_frame_words, 0xFF,
         (words - num_frame_words) * sizeof(u64));
  u64 old_end = (u64)num_frame_words * 64 * PAGE_SIZE;
  frame_bitmap = grown;
  num_frame_words = words;
  frame_lock_release(&held);

  free_available_ram(tags, old_end, words * 64 * PAGE_SIZE);
  reserve_modules(tags);
  kprintf("frame bitmap: %lu KB, reaching %lu MB\n",
          (unsigned long)(words * sizeof(u64) / 1024),
          (unsigned long)(ram_end >> 20));
}

// Sized from the real memory map rather than the bitmap's 4GB capacity, so
// a small machine pays for what it has. Before frames_free is seeded: the
// frames this very allocation takes are stamped as nobody's, which they are.
static void frame_owner_init(void) {
  u64 frames = available_frame_limit;
  if (0 == frames) {
    return;
  }
  u32 *ids = ksbrk(frames * sizeof(u32), &kernel_allocator);
  if (!ids) {
    panic("frame owner table: no room for %lu ids", (unsigned long)frames);
  }
  struct frame_owner *slots =
      ksbrk(frames * sizeof(struct frame_owner), &kernel_allocator);
  if (!slots) {
    panic("frame owner table: no room for %lu slots", (unsigned long)frames);
  }
  u32 *sharers = ksbrk(frames * sizeof(u32), &kernel_allocator);
  if (!sharers) {
    panic("frame owner table: no room for %lu sharer counts",
          (unsigned long)frames);
  }
  frame_owner_id = ids;
  frame_owners = slots;
  frame_sharers = sharers;
  frame_owner_slots = frames;
  kprintf("frame owner table: %lu frames, %lu KB ids + %lu KB slots + %lu KB "
          "sharers\n",
          (unsigned long)frames, (unsigned long)(frames * sizeof(u32) / 1024),
          (unsigned long)(frames * sizeof(struct frame_owner) / 1024),
          (unsigned long)(frames * sizeof(u32) / 1024));
}

static struct multiboot_tag *boot_tags;
static u64 boot_ram_end;

void frame_init(struct multiboot_tag *tags) {
  memset(frames_boot, 0xFF, sizeof(frames_boot));
  boot_tags = tags;
  boot_ram_end =
      free_available_ram(tags, 0, (u64)BOOT_FRAME_WORDS * 64 * PAGE_SIZE);
  // Never handed out: paddr_t 0 names no frame.
  frame_mark_used(0, PAGE_SIZE);
  record_ram_ranges(tags);
  reserve_modules(tags);
}

void frame_init_tables(void) {
  frames_grow(boot_tags, boot_ram_end);
  frame_owner_init();
  // Seeded once every boot reservation is in the bitmap, after which every
  // bitmap change keeps it.
  frames_free = count_free_frames();
  kprintf("start num_free_frames: %lu\n", frames_free);
}
