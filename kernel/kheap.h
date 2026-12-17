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
bool kheap_owns(void *p);
// Frees `p` and returns true when `p` is kheap's; false otherwise.
bool kheap_free(void *p);
// The size of the class `p` was allocated from. `p` must be kheap's.
size_t kheap_object_size(void *p);

// For an allocator whose last reference is gone: gives up its empty pages
// now, and each page as it empties from here on.
void kheap_close(struct object *alloc);
// Frees the heap of an allocator nothing is charged to, which therefore
// holds no page.
void kheap_destroy(struct object *alloc);

// Carved pages and reserved extents, for the memory census.
void kheap_stats(u64 *out_pages, u64 *out_extents);

#endif // KHEAP_H
