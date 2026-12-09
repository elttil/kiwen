// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <atomic.h>
#include <error.h>
#include <kmalloc.h>
#include <kprintf.h>
#include <mmu.h>
#include <object.h>
#include <shm.h>
#include <sys/mman.h>
#include <syscalls.h>
#include <task.h>

_Static_assert(MAP_FIXED_FLOOR == MMU_USER_SPACE_FLOOR &&
                   MAP_FIXED_LIMIT == MMU_USER_MAP_LIMIT,
               "the MAP_FIXED range userland checks against is the kernel's");

static vaddr_t mapping_end(const struct memory_mapping *map) {
  return align_up_int((vaddr_t)map->address + map->length, PAGE_SIZE);
}

void task_mappings_lock(struct process *p) {
  lock_acquire(&p->mappings_lock);
  p->mappings_holder = get_current_task();
}

void task_mappings_unlock(struct process *p) {
  p->mappings_holder = NULL;
  lock_release(&p->mappings_lock);
}

bool task_mappings_lock_for_fault(struct process *p) {
  // A ring-0 fault from inside a mapping operation already holds it.
  if (p->mappings_holder == get_current_task()) {
    return false;
  }
  task_mappings_lock(p);
  return true;
}

static struct memory_mapping *order_map(const struct process *p, u64 i) {
  struct memory_mapping *map = NULL;
  bool found = list_memory_get(&p->mappings, p->mapping_order[i], &map);
  sa_assert_check(found);
  return map;
}

// The first position whose mapping ends above `addr`.
static u64 order_search(const struct process *p, vaddr_t addr) {
  u64 lo = 0;
  u64 hi = p->mapping_order_length;
  while (lo < hi) {
    u64 mid = lo + (hi - lo) / 2;
    if (mapping_end(order_map(p, mid)) <= addr) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

static struct memory_mapping *mapping_at(const struct process *p,
                                         const void *addr) {
  u64 i = order_search(p, (vaddr_t)addr);
  if (i == p->mapping_order_length) {
    return NULL;
  }
  struct memory_mapping *map = order_map(p, i);
  return map->address <= addr ? map : NULL;
}

static WARN_UNUSED bool order_reserve(struct process *p, struct object *alloc,
                                      u64 extra) {
  u64 needed = p->mapping_order_length + extra;
  if (needed <= p->mapping_order_capacity) {
    return true;
  }
  u64 capacity = 2 * p->mapping_order_capacity;
  if (capacity < needed) {
    capacity = align_up_int(needed, 128);
  }
  u32 *slots =
      krecalloc_from(alloc, p->mapping_order, capacity, sizeof(*slots));
  if (!slots) {
    return false;
  }
  p->mapping_order = slots;
  p->mapping_order_capacity = capacity;
  return true;
}

// `slot`'s mapping must not overlap any other, and order_reserve() must have
// made room.
static void order_insert(struct process *p, u32 slot) {
  struct memory_mapping *map = NULL;
  bool found = list_memory_get(&p->mappings, slot, &map);
  sa_assert_check(found);
  sa_assert_check(map);
  sa_assert_check(p->mapping_order_length < p->mapping_order_capacity);
  u64 at = order_search(p, (vaddr_t)map->address);
  for (u64 i = p->mapping_order_length; i > at; i--) {
    p->mapping_order[i] = p->mapping_order[i - 1];
  }
  p->mapping_order[at] = slot;
  p->mapping_order_length++;
}

// Before the slot is removed from `mappings`.
static void order_delete(struct process *p, struct memory_mapping *map) {
  u64 at = order_search(p, (vaddr_t)map->address);
  sa_assert_check(at < p->mapping_order_length && order_map(p, at) == map);
  p->mapping_order_length--;
  for (u64 i = at; i < p->mapping_order_length; i++) {
    p->mapping_order[i] = p->mapping_order[i + 1];
  }
}

// Slots are kept across a fork, so the parent's order is the child's.
WARN_UNUSED bool task_clone_mapping_order(struct process *p,
                                          const struct process *parent,
                                          struct object *alloc) {
  p->mapping_order = NULL;
  p->mapping_order_length = 0;
  p->mapping_order_capacity = 0;
  if (!order_reserve(p, alloc, parent->mapping_order_length)) {
    return false;
  }
  memcpy(p->mapping_order, parent->mapping_order,
         parent->mapping_order_length * sizeof(*p->mapping_order));
  p->mapping_order_length = parent->mapping_order_length;
  return true;
}

// Every region a user fault can reach is a mapping, image PT_LOADs included,
// so an address none covers has no payer and its fault is refused.
struct object *task_alloc_for_fault(struct process *p, void *address) {
  struct memory_mapping *map = mapping_at(p, address);
  // Every fill is for a write: an unbacked page reads without faulting.
  if (!map || !(map->prot & PROT_WRITE)) {
    return NULL;
  }
  // A sibling's munmap may drop the mapping's own reference.
  atomic_fetch_add_u32(&map->allocator->references, 1);
  return map->allocator;
}

// Slot-indexed, so a partial charge unwinds exactly the slots it touched.
void task_credit_child_mappings(struct process *p, u32 upto) {
  for (u32 i = 0; i < upto; i++) {
    struct memory_mapping *map;
    if (!list_memory_get(&p->mappings, i, &map)) {
      break;
    }
    if (!map) {
      continue;
    }
    alloc_credit_virtual(map->allocator, align_up_int(map->length, PAGE_SIZE));
  }
}

// Address space only; frame_alloc() charges copied frames. An object mapping
// keeps its payer.
WARN_UNUSED err_t task_charge_child_mappings(struct process *p,
                                             struct object *alloc) {
  for (u32 i = 0;; i++) {
    struct memory_mapping *map;
    if (!list_memory_get(&p->mappings, i, &map)) {
      return ERROR_SUCCESS;
    }
    if (!map) {
      continue;
    }
    if (!map->obj) {
      // process_fork() takes the reference once nothing can fail.
      map->allocator = alloc;
    }
    err_t rc = alloc_charge_virtual(map->allocator,
                                    align_up_int(map->length, PAGE_SIZE));
    if (ERROR_SUCCESS != rc) {
      task_credit_child_mappings(p, i);
      return rc;
    }
  }
}

// The calling process's pages into p->directory, in address order so
// neighbours share a table. Under the caller's mappings_lock.
WARN_UNUSED bool task_fork_mapped_pages(struct process *p,
                                        struct object *alloc) {
  struct mmu_user_held parent = mmu_fork_begin(p->directory);
  bool ok = true;
  for (u64 i = 0; ok && i < p->mapping_order_length; i++) {
    struct memory_mapping *map = order_map(p, i);
    ok = mmu_fork_range(&parent, p->directory, map->address, map->length,
                        map->obj ? MMU_FORK_ALIAS : MMU_FORK_COW, alloc);
  }
  mmu_fork_end(&parent);
  return ok;
}

// task_free_mapping_copies() finds copies by comparing slots.
WARN_UNUSED err_t task_copy_mappings(struct process *p, struct object *alloc) {
  for (u32 i = 0; i < p->mappings.length; i++) {
    struct memory_mapping *map;
    if (!list_memory_get(&p->mappings, i, &map)) {
      continue;
    }
    if (!map) {
      continue;
    }
    struct memory_mapping *copy = kmalloc_from(alloc, sizeof(*copy));
    if (!copy) {
      return ERROR_NO_MEMORY;
    }
    *copy = *map;
    if (!list_memory_set(&p->mappings, alloc, i, copy)) {
      kfree(copy);
      return ERROR_NO_MEMORY;
    }
  }
  return ERROR_SUCCESS;
}

void task_free_mapping_copies(struct process *p, struct process *parent) {
  for (u32 i = 0; i < p->mappings.length; i++) {
    struct memory_mapping *mine;
    if (!list_memory_get(&p->mappings, i, &mine)) {
      continue;
    }
    if (!mine) {
      continue;
    }
    struct memory_mapping *theirs = NULL;
    UNUSED(list_memory_get(&parent->mappings, i, &theirs));
    if (mine != theirs) {
      kfree(mine);
    }
  }
}

static bool prot_valid(int prot) {
  const int known = PROT_READ | PROT_WRITE | PROT_EXEC;
  return 0 != (prot & known) && 0 == (prot & ~known);
}

WARN_UNUSED static err_t allocate(struct memory_mapping *map, void *addr,
                                  size_t length, int prot, int flags, int od,
                                  off_t offset, void **out,
                                  struct object *alloc) {
  if (!prot_valid(prot)) {
    return ERROR_INVALID_ARGUMENT;
  }
  map->prot = prot;
  map->flags = flags;
  (void)offset;
  if (flags & MAP_STACK) {
    if (!(flags & MAP_ANONYMOUS) || !(flags & MAP_PRIVATE)) {
      return ERROR_MMAP_INVALID_FLAGS;
    }
  }

  if ((flags & MAP_ANONYMOUS) && !(flags & MAP_SHARED)) {
    void *ptr = addr;
    u64 pte = MMU_FLAG_RW | MMU_FLAG_USER | MMU_FLAG_FAKE_ALLOCATION;
    if (flags & MAP_FIXED) {
      TRY(mmu_setup_user_fixed_region(addr, length, true, pte, alloc));
    } else {
      TRY(mmu_setup_user_random_region(addr, length, true, pte, alloc, &ptr));
    }
    map->obj = NULL;
    map->address = ptr;
    map->length = length;
    if (out) {
      *out = ptr;
    }
    return ERROR_SUCCESS;
  }
  struct object *obj;
  if (flags & MAP_ANONYMOUS) {
    TRY(shm_object_create(length, alloc, &obj));
    offset = 0;
  } else {
    if (flags & MAP_FIXED) {
      return ERROR_MMAP_INVALID_FLAGS;
    }
    GET_OD(od, &obj);
  }

  void *r = NULL;
  // What the object mapped, not what was asked: raw_task_munmap() unmaps
  // map->length, so a shorter one leaves PTEs behind.
  size_t mapped = length;
  err_t e =
      object_mmap(obj, addr, length, prot, flags, (size_t)offset, &mapped, &r);
  if (flags & MAP_ANONYMOUS) {
    // The mapping's own reference is the only one left.
    object_release(obj);
  }
  if (ERROR_SUCCESS != e) {
    return e;
  }
  map->obj = obj;
  map->address = r;
  map->length = mapped;

  ASSIGN_PTR(out, r);
  return ERROR_SUCCESS;
}

// elf_load_memory() has already reserved `address`. Only address space is
// charged here; frame_alloc() charges each page as it faults.
WARN_UNUSED err_t task_add_image_mapping(void *address, size_t length,
                                         struct object *alloc) {
  struct memory_mapping *map = kmalloc_from(alloc, sizeof(*map));
  if (!map) {
    return ERROR_NO_MEMORY;
  }
  map->obj = NULL;
  map->allocator = NULL;
  map->address = address;
  map->length = length;
  map->prot = PROT_READ | PROT_WRITE | PROT_EXEC;
  map->flags = MAP_ANONYMOUS | MAP_PRIVATE;

  err_t rc = alloc_charge_virtual(alloc, align_up_int(length, PAGE_SIZE));
  if (ERROR_SUCCESS != rc) {
    kfree(map);
    return rc;
  }

  // release_removed() drops this once.
  atomic_fetch_add_u32(&alloc->references, 1);
  map->allocator = alloc;
  map->next_removed = NULL;

  struct process *p = get_current_task()->process;
  u32 index;
  task_mappings_lock(p);
  if (!order_reserve(p, alloc, 1)) {
    task_mappings_unlock(p);
    goto err_add_image_mapping;
  }
  if (!list_memory_add(&p->mappings, alloc, map, &index)) {
    task_mappings_unlock(p);
    goto err_add_image_mapping;
  }
  order_insert(p, index);
  task_mappings_unlock(p);
  return ERROR_SUCCESS;
err_add_image_mapping:
  alloc_credit_virtual(alloc, align_up_int(length, PAGE_SIZE));
  object_release(alloc);
  kfree(map);
  return ERROR_NO_MEMORY;
}

// An object owns its frames and frees them on its last reference.
static void unmap_range(struct memory_mapping *map, vaddr_t start, vaddr_t end,
                        struct mmu_unmap_batch *batch) {
  mmu_unmap_frames_batched((void *)start, end - start, !map->obj, batch);
  alloc_credit_virtual(map->allocator, end - start);
}

// Under mappings_lock. The references go in release_removed(), once it is
// dropped: an object's teardown may take locks a mapping operation holds.
static void remove_mapping(struct memory_mapping *map,
                           struct memory_mapping **removed,
                           struct mmu_unmap_batch *batch) {
  vaddr_t start = (vaddr_t)map->address;
  unmap_range(map, start, mapping_end(map), batch);
  map->next_removed = *removed;
  *removed = map;
}

static void release_removed(struct memory_mapping *removed) {
  while (removed) {
    struct memory_mapping *map = removed;
    removed = map->next_removed;
    struct object *alloc = map->allocator;
    struct object *obj = map->obj;
    kfree(map);
    object_release(alloc);
    if (obj) {
      object_release(obj);
    }
  }
}

// Cuts [start, end) out of the middle of `map`, leaving a piece either side.
WARN_UNUSED static err_t split_out(struct process *p,
                                   struct memory_mapping *map, vaddr_t start,
                                   vaddr_t end) {
  vaddr_t map_end = mapping_end(map);
  struct memory_mapping *tail = kmalloc_from(map->allocator, sizeof(*tail));
  if (!tail) {
    return ERROR_NO_MEMORY;
  }
  *tail = *map;
  tail->next_removed = NULL;
  tail->address = (void *)end;
  tail->length = map_end - end;
  u32 index;
  if (!order_reserve(p, map->allocator, 1)) {
    kfree(tail);
    return ERROR_NO_MEMORY;
  }
  if (!list_memory_add(&p->mappings, map->allocator, tail, &index)) {
    kfree(tail);
    return ERROR_NO_MEMORY;
  }
  atomic_fetch_add_u32(&tail->allocator->references, 1);
  if (tail->obj) {
    atomic_fetch_add_u32(&tail->obj->references, 1);
  }
  map->length = start - (vaddr_t)map->address;
  order_insert(p, index);
  unmap_range(map, start, end, NULL);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_munmap(void *addr, size_t length) {
  vaddr_t start = (vaddr_t)addr;
  vaddr_t end;
  if (0 == length || 0 != start % PAGE_SIZE ||
      __builtin_add_overflow(start, length, &end) || end > MMU_USER_MAP_LIMIT) {
    return ERROR_INVALID_ARGUMENT;
  }
  end = align_up_int(end, PAGE_SIZE);

  struct process *p = get_current_task()->process;
  struct memory_mapping *removed = NULL;
  err_t err = ERROR_MMAP_INVALID_MAP;
  task_mappings_lock(p);
  for (u64 i = order_search(p, start); i < p->mapping_order_length;) {
    u32 slot = p->mapping_order[i];
    struct memory_mapping *map = order_map(p, i);
    vaddr_t map_start = (vaddr_t)map->address;
    vaddr_t map_end = mapping_end(map);
    if (end <= map_start) {
      break;
    }
    err = ERROR_SUCCESS;
    if (map_start < start && end < map_end) {
      // Mappings never overlap, so no other one meets the range.
      err = split_out(p, map, start, end);
      break;
    }
    if (start <= map_start && map_end <= end) {
      order_delete(p, map);
      list_memory_remove(&p->mappings, slot);
      remove_mapping(map, &removed, NULL);
      continue;
    }
    i++;
    if (start <= map_start) {
      map->address = (void *)end;
      map->length = map_end - end;
      unmap_range(map, map_start, end, NULL);
    } else {
      map->length = start - map_start;
      unmap_range(map, start, map_end, NULL);
    }
  }
  task_mappings_unlock(p);
  release_removed(removed);
  return err;
}

// `piece` takes [at, end of `map`) and `map` keeps the rest. The list and
// the order have room for it: task_mprotect() reserved it.
static void split_at(struct process *p, struct memory_mapping *map, vaddr_t at,
                     struct memory_mapping *piece) {
  *piece = *map;
  piece->next_removed = NULL;
  piece->address = (void *)at;
  piece->length = mapping_end(map) - at;
  u32 index;
  bool added = list_memory_add(&p->mappings, map->allocator, piece, &index);
  sa_assert_check(added);
  atomic_fetch_add_u32(&piece->allocator->references, 1);
  if (piece->obj) {
    atomic_fetch_add_u32(&piece->obj->references, 1);
  }
  map->length = at - (vaddr_t)map->address;
  order_insert(p, index);
}

WARN_UNUSED err_t task_mprotect(void *addr, size_t length, int prot) {
  vaddr_t start = (vaddr_t)addr;
  vaddr_t end;
  if (0 == length || 0 != start % PAGE_SIZE || !prot_valid(prot) ||
      __builtin_add_overflow(start, length, &end) || end > MMU_USER_MAP_LIMIT) {
    return ERROR_INVALID_ARGUMENT;
  }
  end = align_up_int(end, PAGE_SIZE);

  struct process *p = get_current_task()->process;
  struct list_memory_ctx *maps = &p->mappings;
  task_mappings_lock(p);
  // Mappings never overlap, so the range is covered exactly when the
  // overlaps add up to it. Only the first and last can need splitting.
  u64 covered = 0;
  struct memory_mapping *pieces[2] = {NULL, NULL};
  u64 needed = 0;
  bool short_of_memory = false;
  u64 first = order_search(p, start);
  for (u64 i = first; i < p->mapping_order_length; i++) {
    struct memory_mapping *map = order_map(p, i);
    vaddr_t map_start = (vaddr_t)map->address;
    vaddr_t map_end = mapping_end(map);
    if (end <= map_start) {
      break;
    }
    covered += (map_end < end ? map_end : end) -
               (map_start > start ? map_start : start);
    for (int cut = (map_start < start) + (end < map_end); cut > 0; cut--) {
      sa_assert_check(needed < 2);
      struct memory_mapping *piece =
          kmalloc_from(map->allocator, sizeof(*piece));
      pieces[needed++] = piece;
      if (!piece) {
        short_of_memory = true;
        continue;
      }
      if (!list_memory_reserve(maps, map->allocator, maps->length + 2)) {
        short_of_memory = true;
        continue;
      }
      if (!order_reserve(p, map->allocator, 2)) {
        short_of_memory = true;
      }
    }
  }
  if (covered != end - start || short_of_memory) {
    task_mappings_unlock(p);
    for (u64 i = 0; i < needed; i++) {
      kfree(pieces[i]);
    }
    return short_of_memory ? ERROR_NO_MEMORY : ERROR_MMAP_INVALID_MAP;
  }

  u64 used = 0;
  for (u64 i = first; i < p->mapping_order_length; i++) {
    struct memory_mapping *map = order_map(p, i);
    if (end <= (vaddr_t)map->address) {
      break;
    }
    if ((vaddr_t)map->address < start) {
      struct memory_mapping *inside = pieces[used++];
      split_at(p, map, start, inside);
      map = inside;
      i++;
    }
    if (end < mapping_end(map)) {
      split_at(p, map, end, pieces[used++]);
    }
    map->prot = prot;
  }
  sa_assert_check(used == needed);
  mmu_set_user_writable(addr, end - start, 0 != (prot & PROT_WRITE));
  task_mappings_unlock(p);
  return ERROR_SUCCESS;
}

// Under mappings_lock, so a sibling's fault never finds the half-built map.
static WARN_UNUSED err_t task_mmap_locked(struct process *p,
                                          struct object *alloc, void *addr,
                                          size_t length, int prot, int flags,
                                          int od, off_t offset, void **out,
                                          u32 *out_index) {
  struct memory_mapping *map = kmalloc_from(alloc, sizeof(*map));
  if (!map) {
    return ERROR_NO_MEMORY;
  }

  map->allocator = NULL;
  map->next_removed = NULL;

  u32 index;
  if (!order_reserve(p, alloc, 1)) {
    kfree(map);
    return ERROR_NO_MEMORY;
  }
  if (!list_memory_add(&p->mappings, alloc, map, &index)) {
    kfree(map);
    return ERROR_NO_MEMORY;
  }

  err_t rc;

  // Charged before the region exists, so a refusal costs nothing to undo.
  if (ERROR_SUCCESS !=
      (rc = alloc_charge_virtual(alloc, align_up_int(length, PAGE_SIZE)))) {
    kfree(map);
    list_memory_remove(&p->mappings, index);
    return rc;
  }

  if (ERROR_SUCCESS !=
      (rc = allocate(map, addr, length, prot, flags, od, offset, out, alloc))) {
    alloc_credit_virtual(alloc, align_up_int(length, PAGE_SIZE));
    kfree(map);
    list_memory_remove(&p->mappings, index);
    return rc;
  }

  // An object mapped whole can exceed the request; charge what is mapped.
  u64 charged = align_up_int(length, PAGE_SIZE);
  u64 occupied = align_up_int(map->length, PAGE_SIZE);
  if (occupied > charged) {
    rc = alloc_charge_virtual(alloc, occupied - charged);
    if (ERROR_SUCCESS != rc) {
      mmu_unmap_frames(map->address, map->length, false);
      if (map->obj) {
        object_release(map->obj);
      }
      alloc_credit_virtual(alloc, charged);
      kfree(map);
      list_memory_remove(&p->mappings, index);
      return rc;
    }
  }

  // Keeps the allocator alive until this mapping credits it back.
  atomic_fetch_add_u32(&alloc->references, 1);
  map->allocator = alloc;
  order_insert(p, index);

  *out_index = index;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_mmap_from(struct object *alloc, void *addr,
                                 size_t length, int prot, int flags, int od,
                                 off_t offset, struct ubuf out) {
  if (0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct process *p = get_current_task()->process;
  void *mapped = NULL;
  u32 index = 0;
  struct memory_mapping *removed = NULL;
  task_mappings_lock(p);
  err_t rc = task_mmap_locked(p, alloc, addr, length, prot, flags, od, offset,
                              &mapped, &index);
  // Under the same lock, so no sibling can touch a mapping the caller was
  // never told about before it goes again.
  if (ERROR_SUCCESS == rc) {
    if (ERROR_SUCCESS != (rc = UBUF_PUT(out, mapped))) {
      struct memory_mapping *map = NULL;
      bool found = list_memory_get(&p->mappings, index, &map);
      sa_assert_check(found);
      sa_assert_check(map);
      order_delete(p, map);
      list_memory_remove(&p->mappings, index);
      remove_mapping(map, &removed, NULL);
    }
  }
  task_mappings_unlock(p);
  release_removed(removed);
  return rc;
}

WARN_UNUSED err_t task_mmap(void *addr, size_t length, int prot, int flags,
                            int od, off_t offset, struct ubuf out,
                            int alloc_od) {
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  return task_mmap_from(alloc, addr, length, prot, flags, od, offset, out);
}

// `kept` is sorted by address.
// Under mappings_lock.
static void unmap_all_except(struct process *p,
                             struct memory_mapping *const *kept, u64 count,
                             struct memory_mapping **removed) {
  // One flush for the whole sweep, or one per mapping without the array.
  enum { SWEEP_FRAMES = 512 };
  paddr_t *frames =
      kmalloc_from(&kernel_allocator, SWEEP_FRAMES * sizeof(paddr_t));
  struct mmu_unmap_batch sweep = {frames, 0, SWEEP_FRAMES, false};
  struct mmu_unmap_batch *batch = frames ? &sweep : NULL;

  struct list_memory_ctx *maps = &p->mappings;
  for (u32 j = 0;; j++) {
    struct memory_mapping *map;
    if (!list_memory_get(maps, j, &map)) {
      break;
    }
    bool keep = !map;
    for (u64 i = 0; !keep && i < count; i++) {
      keep = (map == kept[i]);
    }
    if (keep) {
      continue;
    }
    list_memory_remove(maps, j);
    remove_mapping(map, removed, batch);
  }
  u64 live = 0;
  for (u64 i = 0; i < p->mapping_order_length; i++) {
    if (list_memory_is_used(maps, p->mapping_order[i])) {
      p->mapping_order[live++] = p->mapping_order[i];
    }
  }
  p->mapping_order_length = live;

  // Unmaps but never frees: a frame no mapping accounts for may still be
  // owned, and leaking it only costs memory.
  u64 stray = 0;
  vaddr_t cursor = 0;
  for (u64 i = 0; i < count; i++) {
    vaddr_t start = (vaddr_t)kept[i]->address;
    if (start > cursor) {
      stray += mmu_unmap_frames_batched((void *)cursor, start - cursor, false,
                                        batch);
    }
    vaddr_t end = mapping_end(kept[i]);
    if (end > cursor) {
      cursor = end;
    }
  }
  if (cursor < MMU_USER_MAP_LIMIT) {
    stray += mmu_unmap_frames_batched(
        (void *)cursor, MMU_USER_MAP_LIMIT - cursor, false, batch);
  }
  if (batch) {
    mmu_unmap_settle(batch);
    kfree(frames);
  }
  if (stray) {
    kprintf("[task] pid=%lu left %lu mapped user pages outside its mapping "
            "list\n",
            (unsigned long)p->pid, (unsigned long)stray);
  }
}

void task_delete_maps(struct process *p) {
  struct memory_mapping *removed = NULL;
  task_mappings_lock(p);
  unmap_all_except(p, NULL, 0, &removed);
  task_mappings_unlock(p);
  release_removed(removed);
}

WARN_UNUSED err_t task_munmap_all_except(struct ubuf keep_buf, u64 count) {
  if (count > MUNMAP_KEEP_MAX) {
    return ERROR_INVALID_ARGUMENT;
  }
  // Copied first: an address may sit in a mapping this call removes.
  void *keep[MUNMAP_KEEP_MAX];
  TRY(copyin(keep, keep_buf, count * sizeof(void *)));
  struct process *p = get_current_task()->process;
  // Exec: the siblings run in the address space this empties.
  lock_acquire(&p->death_lock);
  bool alone = (1 == p->live_threads);
  lock_release(&p->death_lock);
  if (!alone) {
    return ERROR_OPERATION_NOT_SUPPORTED;
  }
  struct memory_mapping *kept[MUNMAP_KEEP_MAX];
  task_mappings_lock(p);
  for (u64 i = 0; i < count; i++) {
    struct memory_mapping *map = mapping_at(p, keep[i]);
    if (!map) {
      task_mappings_unlock(p);
      return ERROR_MMAP_INVALID_MAP;
    }
    u64 j = i;
    for (; j > 0 && kept[j - 1]->address > map->address; j--) {
      kept[j] = kept[j - 1];
    }
    kept[j] = map;
  }
  struct memory_mapping *removed = NULL;
  unmap_all_except(p, kept, count, &removed);
  task_mappings_unlock(p);
  release_removed(removed);
  mmu_reset_user_ranges(p->directory);
  return ERROR_SUCCESS;
}
