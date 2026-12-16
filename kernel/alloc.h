// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef ALLOC_H
#define ALLOC_H
#include <error.h>
#include <object.h>
#include <stdbool.h>
#include <typedefs.h>
#include <ubuf.h>

WARN_UNUSED err_t task_alloc_resolve(int alloc_od, struct object **out);
// Limits never widen, so minting needs no privilege.
WARN_UNUSED err_t task_alloc_mint(int parent_od, u64 tier, u64 limit,
                                  struct ubuf out_od);
WARN_UNUSED err_t task_alloc_reduce(int od, u64 limit);
WARN_UNUSED err_t task_alloc_query(int od, struct ubuf out_limit,
                                   struct ubuf out_left);
WARN_UNUSED err_t alloc_root_object_create(struct object **out);

// For an OBJECT_TYPE_ALLOCATOR whose last reference is gone. The object
// stays until nothing is charged to it, and alloc_reap() frees it.
void alloc_closed(struct object *obj);
// Frees the closed allocators nothing is charged to any more. Only where no
// lock is held: each releases its minter, which can close in turn.
void alloc_reap(void);
// A reference on `alloc` for something that will charge it later.
void alloc_hold(struct object *alloc);
void alloc_release(struct object *alloc);
#endif
