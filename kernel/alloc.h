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
WARN_UNUSED err_t task_alloc_mint(int parent_od, u64 tier, u64 virtual_limit,
                                  u64 resident_limit, struct ubuf out_od);
WARN_UNUSED err_t task_alloc_reduce(int od, u64 virtual_limit,
                                    u64 resident_limit);
WARN_UNUSED err_t alloc_root_object_create(struct object **out);

WARN_UNUSED err_t alloc_charge_virtual(struct object *alloc, u64 bytes);
void alloc_credit_virtual(struct object *alloc, u64 bytes);

// What an OBJECT_TYPE_ALLOCATOR gives back when its last reference goes.
void alloc_object_released(struct object *obj);
// Lockless: frame.c calls these with its lock held.
WARN_UNUSED bool alloc_charge_frames(struct object *alloc, u64 frames);
void alloc_credit_frames(struct object *alloc, u64 frames);
// A reference for as long as an owner slot names `alloc`.
void alloc_hold(struct object *alloc);
void alloc_release(struct object *alloc);
#endif
