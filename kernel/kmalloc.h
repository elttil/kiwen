// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef KMALLOC_H
#define KMALLOC_H
#include <error.h>
#include <stddef.h>
struct object;
#include <typedefs.h>

void kmalloc_allocate_heap(void);

void kmalloc_scan(void);

// `alloc` pays, charged per page by whichever tier the size lands in -
// kheap below KHEAP_MAX_OBJECT, the guard-paged region above it. Kernel
// memory that no process asked for names kernel_allocator.
void *kmalloc_from(struct object *alloc, size_t s);
void *kcalloc_from(struct object *alloc, size_t nelem, size_t elsize);
// `ptr` must come from kcalloc_from() or krecalloc_from(): growth within the
// slot relies on the slot's tail still being zero.
void *krecalloc_from(struct object *alloc, void *ptr, size_t nelem,
                     size_t elsize);
void kfree(const void *p);
void kmalloc_init(void);
// Allocation-failure injection - see kmalloc.c. kmalloc_fault_at is the
// ordinal to refuse, zero for none; kmalloc_ordinal_get() is how many
// allocations have been made, which is the range a sweep picks from.
extern u64 kmalloc_fault_at;
extern u64 kmalloc_fault_count;
u64 kmalloc_ordinal_get(void);
#endif
