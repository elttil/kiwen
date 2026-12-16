// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef FRAME_H
#define FRAME_H
#include <error.h>
#include <stdbool.h>
#include <typedefs.h>

// Physical frames: which exist, which are free, and who paid for each.
// Nothing here reads a page table.

struct object;
struct multiboot_tag;

// Boot, in this order. frame_init() frees what the memory map calls
// available below 4GB, less the modules.
void frame_init(struct multiboot_tag *tags);
// Takes [start, end) for something frame_alloc() did not hand out.
void frame_mark_used(paddr_t start, paddr_t end);
// Once ksbrk() works: reaches RAM above 4GB and sizes the per-frame tables.
void frame_init_tables(void);

// `count` frames into `frames`, unzeroed and in no order, charged to `alloc`.
// False with nothing taken when `alloc` cannot afford them or too few are
// free.
WARN_UNUSED bool frame_alloc(paddr_t *frames, u64 count, struct object *alloc);
// The same as one physically contiguous run starting at `*out`, which can
// fail to fragmentation with plenty free.
WARN_UNUSED bool frame_alloc_contiguous(u64 count, struct object *alloc,
                                        paddr_t *out);
// Drops one hold on `frame`; the last frees it at once and credits whoever
// was charged. No core may still reach it through an address in use: a user
// translation is shot down first, a kernel one leaves its address STALE.
void frame_free(paddr_t frame);
// Never freed and never shared from here on, whoever asks.
void frame_pin(paddr_t frame);

// One more hold on `frame`, each dropped by a frame_free(). False
// when the frame cannot be shared.
WARN_UNUSED bool frame_share(paddr_t frame);
bool frame_is_shared(paddr_t frame);
// Charges `alloc` for a frame some other allocator paid for, and credits
// that one. False if `alloc` cannot afford it, or the frame is out of a
// reserve's run.
WARN_UNUSED bool frame_owner_move(paddr_t frame, struct object *alloc);

// A frame is charged to the allocator that took it and to every allocator
// above it, up to the reserve whose run it came out of: an allocator's
// limit bounds what it and everything minted below it hold.
//
// Takes `frames` as one contiguous run and installs it on `reserve`, out of
// the run `parent` draws on if there is one, and charges it to `parent`.
// False without having taken anything.
WARN_UNUSED bool frame_reserve_acquire(struct object *reserve,
                                       struct object *parent, u64 frames);
// For an allocator whose last reference is gone: nothing will charge it
// again. A reserve's idle frames go back where its run came from. Once
// nothing is charged to it either, frame_take_dead() hands it out. Returns
// the run's bitmap, or NULL, for the caller to kfree().
WARN_UNUSED u64 *frame_payer_close(struct object *alloc);
// Lowers `alloc`'s limit to `limit` if that is lower. A reserve gives back
// the idle frames at the end of its run, down to the new limit. False,
// changing nothing, when it is below what is already charged.
WARN_UNUSED bool frame_payer_lower(struct object *alloc, u64 limit);
// What a draw on `alloc` could ever hold and could take now, in frames.
void frame_payer_measure(struct object *alloc, u64 *limit, u64 *left);
// The closed allocators with nothing charged, linked through dead_next, now
// the caller's to free.
struct object *frame_take_dead(void);

u64 frame_count_free(void);
// Usable RAM in the boot memory map, in frames.
u64 frame_count_total(void);
u64 frame_owner_bytes(void);
// Whether any byte of [start, start + length) is usable RAM in the boot
// memory map.
bool frame_range_overlaps_ram(paddr_t start, u64 length);
#endif // FRAME_H
