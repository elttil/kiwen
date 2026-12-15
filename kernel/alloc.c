// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <atomic.h>
#include <error.h>
#include <frame.h>
#include <kheap.h>
#include <kmalloc.h>
#include <object.h>
#include <syscalls.h>
#include <task.h>

static WARN_UNUSED err_t alloc_mint(struct object *parent, u64 tier, u64 limit,
                                    struct object **out) {
  if (ALLOC_TIER_BEST_EFFORT != tier && ALLOC_TIER_RESERVED != tier) {
    return ERROR_INVALID_ARGUMENT;
  }
  // A reserve takes its whole run of frames up front, so it must be finite.
  if (ALLOC_TIER_RESERVED == tier &&
      (ALLOC_NO_LIMIT == limit || limit > ALLOC_MAX_RESERVE_FRAMES)) {
    return ERROR_INVALID_ARGUMENT;
  }
  // A reserve's frames are already withdrawn; a best-effort child has no pool.
  if (ALLOC_TIER_BEST_EFFORT == tier &&
      ALLOC_TIER_RESERVED == parent->as.allocator.tier) {
    return ERROR_INVALID_ARGUMENT;
  }
  // Never widens: a child's limit is at most its parent's. The mint costs
  // the parent nothing; what the child spends is charged to the parent too.
  u64 parent_limit = atomic_load_u64(&parent->as.allocator.limit);
  if (ALLOC_NO_LIMIT != parent_limit && limit > parent_limit) {
    return ERROR_NO_MEMORY;
  }

  struct object *child = object_allocate(parent, OBJECT_TYPE_ALLOCATOR);
  if (!child) {
    return ERROR_NO_MEMORY;
  }
  child->as.allocator.tier = (enum alloc_tier)tier;
  child->as.allocator.limit = limit;
  atomic_fetch_add_u32(&parent->references, 1);
  child->as.allocator.minter = parent;

  // After the minter is set, so object_release() unwinds both.
  if (ALLOC_TIER_RESERVED == tier) {
    if (!frame_reserve_acquire(child, parent, limit)) {
      object_release(child);
      return ERROR_NO_MEMORY;
    }
  }
  *out = child;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_alloc_mint(int parent_od, u64 tier, u64 limit,
                                  struct ubuf out_od) {
  struct object *parent;
  GET_OD(parent_od, &parent);
  if (OBJECT_TYPE_ALLOCATOR != parent->type) {
    return ERROR_INVALID_OD;
  }
  struct object *child;
  TRY(alloc_mint(parent, tier, limit, &child));
  // A release closes the child, so nothing else needs undoing.
  return task_od_publish(parent, child, out_od);
}

// In place rather than a narrower child, so the allocator keeps its kheap.
WARN_UNUSED err_t task_alloc_reduce(int od, u64 limit) {
  struct object *a;
  GET_OD(od, &a);
  if (OBJECT_TYPE_ALLOCATOR != a->type) {
    return ERROR_INVALID_OD;
  }
  // A reserve's limit is the run of frames it holds, which never changes.
  if (ALLOC_TIER_RESERVED == a->as.allocator.tier &&
      limit < a->as.allocator.limit) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!frame_payer_lower(a, limit)) {
    return ERROR_NO_MEMORY;
  }
  return ERROR_SUCCESS;
}

void alloc_closed(struct object *obj) {
  // Nothing will allocate from its heap again, so its empty pages go now
  // and any that empties later goes as it does.
  kheap_close(obj);
  kfree(frame_payer_close(obj));
}

void alloc_reap(void) {
  for (;;) {
    struct object *list = frame_take_dead();
    if (!list) {
      return;
    }
    while (list) {
      struct object *a = list;
      list = a->as.allocator.dead_next;
      struct object *minter = a->as.allocator.minter;
      kheap_destroy(a);
      kfree(a);
      // Can close the minter, which then joins the list.
      object_release(minter);
    }
  }
}

WARN_UNUSED err_t task_alloc_resolve(int alloc_od, struct object **out) {
  *out = NULL;
  struct object *obj;
  GET_OD(alloc_od, &obj);
  if (OBJECT_TYPE_ALLOCATOR != obj->type) {
    return ERROR_INVALID_OD;
  }
  *out = obj;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t alloc_root_object_create(struct object **out) {
  return alloc_mint(&kernel_allocator, ALLOC_TIER_BEST_EFFORT, ALLOC_NO_LIMIT,
                    out);
}

void alloc_hold(struct object *alloc) {
  sa_assert_check(alloc);
  atomic_fetch_add_u32(&alloc->references, 1);
}

void alloc_release(struct object *alloc) {
  sa_assert_check(alloc);
  object_release(alloc);
}
