// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef KHEAP_H
#define KHEAP_H
#include <object.h>
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

// A slab allocator whose unit is one page and whose pages are charged to
// an allocator capability, so kernel memory allocated on a process's
// behalf is bounded by the same budget its user memory is.

// The largest object kheap serves. Above this a caller keeps using the
// guard-paged tier, which already names an allocator.
#define KHEAP_MAX_OBJECT 1024

void *kheap_alloc(struct object *alloc, size_t size);
// False when `p` did not come from kheap, so a caller can fall through to
// whatever else it uses.
bool kheap_free(void *p);
bool kheap_owns(void *p);
// The object size `p` was allocated out of, or 0 if it is not kheap's.
size_t kheap_object_size(void *p);

// Hands a dying allocator's pages to `parent`, which is the only correct
// thing to do with them: a kernel object outlives the allocator that paid
// for it, and frame_owner_retarget() has already made the frames the
// parent's charge. The pages do not move - same address, same contents -
// only which heap's lists they are on.
void kheap_donate(struct object *dying, struct object *parent);

// Carved pages and reserved extents, for the memory census.
void kheap_stats(u64 *out_pages, u64 *out_extents);

#endif // KHEAP_H
