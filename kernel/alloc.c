// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <atomic.h>
#include <error.h>
#include <frame.h>
#include <kheap.h>
#include <lock.h>
#include <mmu.h>
#include <object.h>
#include <syscalls.h>
#include <task.h>

// ALLOC_NO_LIMIT stays unbounded however much has been spent.
static u64 alloc_remaining(u64 limit, u64 spent) {
  if (ALLOC_NO_LIMIT == limit) {
    return ALLOC_NO_LIMIT;
  }
  return (limit > spent) ? limit - spent : 0;
}

// A spend counter is charged by every process paying with the allocator, under
// different locks or none, so every update is atomic.
static bool spend_take(volatile u64 *spent, u64 limit, u64 amount) {
  u64 was = atomic_load_u64(spent);
  for (;;) {
    if (amount > alloc_remaining(limit, was)) {
      return false;
    }
    // An unlimited allocator's spend is counted too, and must not wrap.
    u64 now;
    if (__builtin_add_overflow(was, amount, &now)) {
      return false;
    }
    if (atomic_compare_exchange_u64(spent, &was, now)) {
      return true;
    }
  }
}

static void spend_give(volatile u64 *spent, u64 amount) {
  u64 was = atomic_fetch_sub_u64(spent, amount);
  sa_assert_check(was >= amount);
}

WARN_UNUSED err_t alloc_charge_virtual(struct object *alloc, u64 bytes) {
  sa_assert_check(alloc);
  // Binds unlimited allocators too: it bounds ring-0 time, not memory.
  if (bytes > ALLOC_MAX_RESERVATION) {
    return ERROR_NO_MEMORY;
  }
  if (!spend_take(&alloc->as.allocator.virtual_spent,
                  alloc->as.allocator.virtual_limit, bytes)) {
    return ERROR_NO_MEMORY;
  }
  return ERROR_SUCCESS;
}

void alloc_credit_virtual(struct object *alloc, u64 bytes) {
  sa_assert_check(alloc);
  spend_give(&alloc->as.allocator.virtual_spent, bytes);
}

// In frames.
static WARN_UNUSED err_t alloc_charge_resident(struct object *alloc,
                                               u64 frames) {
  sa_assert_check(alloc);
  if (!spend_take(&alloc->as.allocator.resident_spent,
                  alloc->as.allocator.resident_limit, frames)) {
    return ERROR_NO_MEMORY;
  }
  return ERROR_SUCCESS;
}

static void alloc_credit_resident(struct object *alloc, u64 frames) {
  sa_assert_check(alloc);
  spend_give(&alloc->as.allocator.resident_spent, frames);
}

// Guards every allocator's children/sibling/minter; taken before frame.c's
// lock. `minter` is uncounted: a release repoints its children under this lock.
static lock_t alloc_tree_lock;

static void alloc_tree_link(struct object *parent, struct object *child) {
  lock_acquire(&alloc_tree_lock);
  child->as.allocator.minter = parent;
  child->as.allocator.sibling = parent->as.allocator.children;
  parent->as.allocator.children = child;
  lock_release(&alloc_tree_lock);
}

// Moves obj's children up to its parent, limits unchanged, and returns the
// parent. Their charges are in obj's spend, which the caller moves. Caller
// holds alloc_tree_lock.
static struct object *alloc_tree_unlink(struct object *obj) {
  // Only kernel_allocator has no minter, and it is never released.
  struct object *parent = obj->as.allocator.minter;
  sa_assert_check(parent);

  struct object **pp = &parent->as.allocator.children;
  while (*pp && *pp != obj) {
    pp = &(*pp)->as.allocator.sibling;
  }
  sa_assert_check(*pp == obj);
  *pp = obj->as.allocator.sibling;
  obj->as.allocator.sibling = NULL;

  struct object *child = obj->as.allocator.children;
  while (child) {
    struct object *next = child->as.allocator.sibling;
    child->as.allocator.minter = parent;
    child->as.allocator.sibling = parent->as.allocator.children;
    parent->as.allocator.children = child;
    child = next;
  }
  obj->as.allocator.children = NULL;
  obj->as.allocator.minter = NULL;
  return parent;
}

// An unlimited child comes only from an unlimited parent, and cost nothing.
static u64 alloc_mint_charge(u64 limit) {
  return (ALLOC_NO_LIMIT == limit) ? 0 : limit;
}

static WARN_UNUSED err_t alloc_mint(struct object *parent, u64 tier,
                                    u64 virtual_limit, u64 resident_limit,
                                    struct object **out) {
  if (ALLOC_TIER_BEST_EFFORT != tier && ALLOC_TIER_RESERVED != tier) {
    return ERROR_INVALID_ARGUMENT;
  }
  // A reserve takes its whole run of frames up front, so it must be finite.
  if (ALLOC_TIER_RESERVED == tier &&
      (ALLOC_NO_LIMIT == resident_limit ||
       resident_limit > ALLOC_MAX_RESERVE_FRAMES)) {
    return ERROR_INVALID_ARGUMENT;
  }
  // A reserve's frames are already withdrawn; a best-effort child has no pool.
  if (ALLOC_TIER_BEST_EFFORT == tier &&
      ALLOC_TIER_RESERVED == parent->as.allocator.tier) {
    return ERROR_INVALID_ARGUMENT;
  }
  // Never widens: a child can only name what its parent still has. Under the
  // tree lock, so a reduce of `parent` either sees this charge or is seen.
  lock_acquire(&alloc_tree_lock);
  if (ALLOC_NO_LIMIT == virtual_limit) {
    if (ALLOC_NO_LIMIT != parent->as.allocator.virtual_limit) {
      goto err_alloc_mint_unlock;
    }
  }
  if (ALLOC_NO_LIMIT == resident_limit) {
    if (ALLOC_NO_LIMIT != parent->as.allocator.resident_limit) {
      goto err_alloc_mint_unlock;
    }
  }
  // A spend, not a cut to the parent's limit: alloc_object_released() gives
  // back only the child's unspent part. Taken before the child is allocated,
  // so neither another mint nor the child's own allocation can pass the same
  // check.
  if (!spend_take(&parent->as.allocator.virtual_spent,
                  parent->as.allocator.virtual_limit,
                  alloc_mint_charge(virtual_limit))) {
    goto err_alloc_mint_unlock;
  }
  if (!spend_take(&parent->as.allocator.resident_spent,
                  parent->as.allocator.resident_limit,
                  alloc_mint_charge(resident_limit))) {
    goto err_alloc_mint_virtual;
  }
  lock_release(&alloc_tree_lock);

  struct object *child = object_allocate(parent, OBJECT_TYPE_ALLOCATOR);
  if (!child) {
    goto err_alloc_mint_spend;
  }
  child->as.allocator.tier = (enum alloc_tier)tier;
  child->as.allocator.virtual_limit = virtual_limit;
  child->as.allocator.resident_limit = resident_limit;

  alloc_tree_link(parent, child);

  // After the spend and the link, so object_release() unwinds both.
  if (ALLOC_TIER_RESERVED == tier) {
    if (!frame_reserve_acquire(child, parent, resident_limit)) {
      object_release(child);
      return ERROR_NO_MEMORY;
    }
  }
  *out = child;
  return ERROR_SUCCESS;
err_alloc_mint_spend:
  spend_give(&parent->as.allocator.resident_spent,
             alloc_mint_charge(resident_limit));
  spend_give(&parent->as.allocator.virtual_spent,
             alloc_mint_charge(virtual_limit));
  return ERROR_NO_MEMORY;
err_alloc_mint_virtual:
  spend_give(&parent->as.allocator.virtual_spent,
             alloc_mint_charge(virtual_limit));
err_alloc_mint_unlock:
  lock_release(&alloc_tree_lock);
  return ERROR_NO_MEMORY;
}

WARN_UNUSED err_t task_alloc_mint(int parent_od, u64 tier, u64 virtual_limit,
                                  u64 resident_limit, struct ubuf out_od) {
  struct object *parent;
  GET_OD(parent_od, &parent);
  if (OBJECT_TYPE_ALLOCATOR != parent->type) {
    return ERROR_INVALID_OD;
  }
  struct object *child;
  TRY(alloc_mint(parent, tier, virtual_limit, resident_limit, &child));
  // A release credits the minter, so nothing else needs undoing.
  return task_od_publish(parent, child, out_od);
}

// Hands `to` a dying allocator's `spent`, less the `charge` `to` paid for it
// at mint.
static void spend_move(volatile u64 *to, u64 spent, u64 charge) {
  if (spent >= charge) {
    atomic_fetch_add_u64(to, spent - charge);
  } else {
    spend_give(to, charge - spent);
  }
}

// In place rather than a narrower child, so the allocator keeps its kheap.
WARN_UNUSED err_t task_alloc_reduce(int od, u64 virtual_limit,
                                    u64 resident_limit) {
  struct object *a;
  GET_OD(od, &a);
  if (OBJECT_TYPE_ALLOCATOR != a->type) {
    return ERROR_INVALID_OD;
  }
  // The old limits are read under the tree lock too, so two reduces cannot
  // both move the minter's charge from the same old limit, nor a slower one
  // raise the limit a faster one set.
  lock_acquire(&alloc_tree_lock);
  u64 old_virtual = a->as.allocator.virtual_limit;
  u64 old_resident = a->as.allocator.resident_limit;
  u64 v = (virtual_limit < old_virtual) ? virtual_limit : old_virtual;
  u64 r = (resident_limit < old_resident) ? resident_limit : old_resident;
  if (v < atomic_load_u64(&a->as.allocator.virtual_spent)) {
    goto err_alloc_reduce_no_memory;
  }
  if (r < atomic_load_u64(&a->as.allocator.resident_spent)) {
    goto err_alloc_reduce_no_memory;
  }
  // A reserve's resident limit is the run of frames it holds.
  if (ALLOC_TIER_RESERVED == a->as.allocator.tier && r != old_resident) {
    goto err_alloc_reduce_invalid;
  }

  u64 virtual_was = alloc_mint_charge(old_virtual);
  u64 virtual_now = alloc_mint_charge(v);
  u64 resident_was = alloc_mint_charge(old_resident);
  u64 resident_now = alloc_mint_charge(r);
  struct object *minter = a->as.allocator.minter;
  if (minter) {
    // Only an unlimited limit made finite raises the charge. That is checked
    // against wrapping alone: an unlimited child was never bound by its
    // minter's limit. Raises first, as only they can fail.
    if (virtual_now > virtual_was) {
      if (!spend_take(&minter->as.allocator.virtual_spent, ALLOC_NO_LIMIT,
                      virtual_now - virtual_was)) {
        goto err_alloc_reduce_no_memory;
      }
    }
    if (resident_now > resident_was) {
      if (!spend_take(&minter->as.allocator.resident_spent, ALLOC_NO_LIMIT,
                      resident_now - resident_was)) {
        goto err_alloc_reduce_virtual;
      }
    }
    if (virtual_now < virtual_was) {
      spend_give(&minter->as.allocator.virtual_spent,
                 virtual_was - virtual_now);
    }
    if (resident_now < resident_was) {
      spend_give(&minter->as.allocator.resident_spent,
                 resident_was - resident_now);
    }
  }
  a->as.allocator.virtual_limit = v;
  a->as.allocator.resident_limit = r;
  lock_release(&alloc_tree_lock);
  return ERROR_SUCCESS;
err_alloc_reduce_virtual:
  if (virtual_now > virtual_was) {
    spend_give(&minter->as.allocator.virtual_spent, virtual_now - virtual_was);
  }
err_alloc_reduce_no_memory:
  lock_release(&alloc_tree_lock);
  return ERROR_NO_MEMORY;
err_alloc_reduce_invalid:
  lock_release(&alloc_tree_lock);
  return ERROR_INVALID_ARGUMENT;
}

void alloc_object_released(struct object *obj) {
  lock_acquire(&alloc_tree_lock);
  struct object *parent = alloc_tree_unlink(obj);

  // `minter` is uncounted, so `parent` can already be at zero with its own
  // release waiting on this lock. The heap goes to the nearest ancestor
  // that is not.
  struct object *heir = parent;
  while (!object_try_pin(heir)) {
    heir = heir->as.allocator.minter;
    sa_assert_check(heir);
  }

  // `parent` takes over obj's spend, which is the children handed to it above
  // and the frames handed to it below, less what it paid at mint: a finite
  // `obj` gives back its unspent part, an unlimited one cost nothing and
  // passes all of its spend up. Before the retarget, so a frame freed from
  // then on credits a count that already holds it.
  u64 resident_before = atomic_load_u64(&obj->as.allocator.resident_spent);
  spend_move(&parent->as.allocator.resident_spent, resident_before,
             alloc_mint_charge(obj->as.allocator.resident_limit));
  spend_move(&parent->as.allocator.virtual_spent,
             atomic_load_u64(&obj->as.allocator.virtual_spent),
             alloc_mint_charge(obj->as.allocator.virtual_limit));

  // To `parent`, with the spend: a dying `parent` hands them on in its own
  // release, which waits on this lock. Before the reserve release, or a free
  // in between frees a frame still reserved.
  frame_owner_retarget(obj, parent);
  // A frame freed before the retarget credited `obj`, so `parent` was handed
  // a spend for it that nothing will give back.
  u64 resident_after = atomic_load_u64(&obj->as.allocator.resident_spent);
  spend_give(&parent->as.allocator.resident_spent,
             resident_before - resident_after);

  u64 *reserve_bits = frame_reserve_release(obj, parent);
  lock_release(&alloc_tree_lock);

  kfree(reserve_bits);
  // Objects it paid for outlive it, so their slab pages must stay routable.
  kheap_donate(obj, heir);
  object_unpin(heir);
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
                    ALLOC_NO_LIMIT, out);
}

bool alloc_charge_frames(struct object *alloc, u64 frames) {
  return ERROR_SUCCESS == alloc_charge_resident(alloc, frames);
}

void alloc_credit_frames(struct object *alloc, u64 frames) {
  alloc_credit_resident(alloc, frames);
}

void alloc_hold(struct object *alloc) {
  sa_assert_check(alloc);
  atomic_fetch_add_u32(&alloc->references, 1);
}

void alloc_release(struct object *alloc) {
  sa_assert_check(alloc);
  object_release(alloc);
}
