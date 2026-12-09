// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef LIST_H
#define LIST_H
#include <kmalloc.h>
struct object;
#include <stdbool.h>
#include <string.h>
#include <typedefs.h>

// An index-addressed table of `type`. An index is stable for as long as
// its entry lives, a freed index is reused by the next add, and whether
// a slot is live is an occupancy bitmap's answer - never the value's.
//
// That last part is what makes `entries` trustworthy: prefix##_mark and
// prefix##_unmark are the only places it moves, and each derives it from
// the bit it just changed. Nothing can write a slot without the count
// following, and removing an index that was never set is a no-op rather
// than a decrement.
//
// `length` is the high-water mark and the bound to iterate to, not the
// number of live entries - num_entries() is that. `remove` lowers it
// over trailing empty slots, but never past a live entry, so every index
// below it stays gettable.
//
// `get` returns false only for an index past `length`; a hole inside
// `length` reads back as a zeroed value, which is what the
// `get(i); if (!v) continue;` callers rely on. `is_used` answers the
// question `get` cannot.
//
// Values and bitmap are two allocations, made on first use rather than
// at init: a list that is never added to owns nothing. `init` therefore
// cannot fail.
//
// A list never knows an allocator. Every call that can grow it takes the
// one the caller is spending, and with NULL it does not grow.
//
// Only the bitmap's new words need zeroing when they grow - a stray set
// bit there is a phantom entry, while a garbage value past the old
// capacity is unreachable, because an index only drops below `length` by
// being written first.

// Bounds the size arithmetic below, nothing else. A maximum index is
// policy and belongs to whoever owns the table - for the od table that
// is TASK_OD_LIMIT.
#define LIST_MAX_INDEX ((u32)1 << 31)

// Capacity is always a multiple of this, so growth is amortised instead
// of per-add. Set it to 1 to make every add allocate, which is what the
// allocation-failure sweep wants: an _add failure is otherwise reachable
// only after a _grow failure, and one refusal cannot produce both. See
// kmalloc.c's kmalloc_fault_at.
//
// The default is also what keeps a list's first allocation inside the
// largest slab class: 128 entries of 8 bytes is exactly 1024, and one
// more would go to mmu_alloc_kernel_with_guardpage() for a page plus two guard
// pages.
#ifndef LIST_GROW_STEP
#define LIST_GROW_STEP 128
#endif
#if LIST_GROW_STEP < 1
#error "LIST_GROW_STEP must be at least 1"
#endif

#define DEFINE_LIST_STRUCT(prefix, type)                                       \
  struct prefix##_ctx {                                                        \
    type *items;                                                               \
    u64 *used;                                                                 \
    u32 length;                                                                \
    u32 capacity;                                                              \
    u32 entries;                                                               \
    u32 first_free;                                                            \
  };                                                                           \
  void prefix##_init(struct prefix##_ctx *ctx);                                \
  void prefix##_free(struct prefix##_ctx *ctx);                                \
  bool prefix##_add(struct prefix##_ctx *ctx, struct object *alloc,            \
                    type value, u32 *index);                                   \
  bool prefix##_add_from_offset(struct prefix##_ctx *ctx,                      \
                                struct object *alloc, type value, u32 offset,  \
                                u32 *index);                                   \
  bool prefix##_get(const struct prefix##_ctx *ctx, u32 index, type *value);   \
  bool prefix##_is_used(const struct prefix##_ctx *ctx, u32 index);            \
  bool prefix##_set(struct prefix##_ctx *ctx, struct object *alloc, u32 index, \
                    type value);                                               \
  void prefix##_remove(struct prefix##_ctx *ctx, u32 index);                   \
  /* Grows the backing arrays to hold `capacity` entries now, so a later */    \
  /* _add below that count cannot allocate and so cannot fail. For a      */   \
  /* caller whose _add happens somewhere a refusal has nowhere to go.     */   \
  WARN_UNUSED bool prefix##_reserve(struct prefix##_ctx *ctx,                  \
                                    struct object *alloc, u32 capacity);       \
  bool prefix##_clone(struct prefix##_ctx *ctx,                                \
                      const struct prefix##_ctx *source,                       \
                      struct object *alloc);                                   \
  u32 prefix##_num_entries(const struct prefix##_ctx *ctx);                    \
  u32 prefix##_capacity(const struct prefix##_ctx *ctx);

#define DEFINE_LIST_FUNCTIONS(prefix, type)                                    \
  static u32 prefix##_bitmap_words(u32 capacity) {                             \
    return (capacity + 63) / 64;                                               \
  }                                                                            \
                                                                               \
  /* The only two places `entries` moves, and both derive it from the bit */   \
  /* they just changed, so it cannot drift from the bitmap. */                 \
  static void prefix##_mark(struct prefix##_ctx *ctx, u32 index) {             \
    u64 bit = (u64)1 << (index % 64);                                          \
    if (!(ctx->used[index / 64] & bit)) {                                      \
      ctx->used[index / 64] |= bit;                                            \
      ctx->entries++;                                                          \
    }                                                                          \
  }                                                                            \
                                                                               \
  static void prefix##_unmark(struct prefix##_ctx *ctx, u32 index) {           \
    u64 bit = (u64)1 << (index % 64);                                          \
    if (ctx->used[index / 64] & bit) {                                         \
      ctx->used[index / 64] &= ~bit;                                           \
      ctx->entries--;                                                          \
    }                                                                          \
  }                                                                            \
                                                                               \
  static bool prefix##_grow(struct prefix##_ctx *ctx, struct object *alloc,    \
                            u32 min_capacity) {                                \
    if (min_capacity <= ctx->capacity) {                                       \
      return true;                                                             \
    }                                                                          \
    if (!alloc || min_capacity > LIST_MAX_INDEX) {                             \
      return false;                                                            \
    }                                                                          \
    u32 capacity = ((min_capacity + LIST_GROW_STEP - 1) / LIST_GROW_STEP) *    \
                   LIST_GROW_STEP;                                             \
    u32 old_words = prefix##_bitmap_words(ctx->capacity);                      \
    u32 new_words = prefix##_bitmap_words(capacity);                           \
                                                                               \
    type *items = krecalloc_from(alloc, ctx->items, capacity, sizeof(type));   \
    if (!items) {                                                              \
      return false;                                                            \
    }                                                                          \
    /* Kept even if the bitmap below fails: capacity is not advanced, so */    \
    /* the slack is unreachable rather than wrong. */                          \
    ctx->items = items;                                                        \
                                                                               \
    u64 *used = krecalloc_from(alloc, ctx->used, new_words, sizeof(u64));      \
    if (!used) {                                                               \
      return false;                                                            \
    }                                                                          \
    ctx->used = used;                                                          \
    /* krecalloc zeroes the new range only when it really reallocates, and */  \
    /* a stray set bit here is a phantom live entry. The values need no */     \
    /* such care: an index past the old capacity cannot be below `length`, */  \
    /* so nothing reads it before a write. */                                  \
    memset(used + old_words, 0, (new_words - old_words) * sizeof(u64));        \
    ctx->capacity = capacity;                                                  \
    return true;                                                               \
  }                                                                            \
                                                                               \
  /* Lowest clear bit at or after `from`, skipping full words whole. */        \
  static bool prefix##_first_clear(const struct prefix##_ctx *ctx, u32 from,   \
                                   u32 *out) {                                 \
    for (u32 i = from; i < ctx->length;) {                                     \
      u32 w = i / 64;                                                          \
      if (~(u64)0 == ctx->used[w]) {                                           \
        i = (w + 1) * 64;                                                      \
        continue;                                                              \
      }                                                                        \
      u32 end = (w + 1) * 64;                                                  \
      if (end > ctx->length) {                                                 \
        end = ctx->length;                                                     \
      }                                                                        \
      for (; i < end; i++) {                                                   \
        if (0 == (ctx->used[w] & ((u64)1 << (i % 64)))) {                      \
          *out = i;                                                            \
          return true;                                                         \
        }                                                                      \
      }                                                                        \
    }                                                                          \
    return false;                                                              \
  }                                                                            \
                                                                               \
  void prefix##_init(struct prefix##_ctx *ctx) {                               \
    ctx->items = NULL;                                                         \
    ctx->used = NULL;                                                          \
    ctx->length = 0;                                                           \
    ctx->capacity = 0;                                                         \
    ctx->entries = 0;                                                          \
    ctx->first_free = 0;                                                       \
  }                                                                            \
                                                                               \
  void prefix##_free(struct prefix##_ctx *ctx) {                               \
    kfree(ctx->items);                                                         \
    kfree(ctx->used);                                                          \
    ctx->items = NULL;                                                         \
    ctx->used = NULL;                                                          \
    ctx->length = 0;                                                           \
    ctx->capacity = 0;                                                         \
    ctx->entries = 0;                                                          \
    ctx->first_free = 0;                                                       \
  }                                                                            \
                                                                               \
  bool prefix##_add_from_offset(struct prefix##_ctx *ctx,                      \
                                struct object *alloc, type value, u32 offset,  \
                                u32 *index) {                                  \
    if (offset < ctx->first_free) {                                            \
      offset = ctx->first_free;                                                \
    }                                                                          \
    u32 i;                                                                     \
    if (!prefix##_first_clear(ctx, offset, &i)) {                              \
      i = (offset > ctx->length) ? offset : ctx->length;                       \
      if (i >= LIST_MAX_INDEX || !prefix##_grow(ctx, alloc, i + 1)) {          \
        return false;                                                          \
      }                                                                        \
      ctx->length = i + 1;                                                     \
    }                                                                          \
    memcpy(ctx->items + i, &value, sizeof(type));                              \
    prefix##_mark(ctx, i);                                                     \
    if (offset == ctx->first_free) {                                           \
      ctx->first_free = i + 1;                                                 \
    }                                                                          \
    if (index) {                                                               \
      *index = i;                                                              \
    }                                                                          \
    return true;                                                               \
  }                                                                            \
                                                                               \
  bool prefix##_add(struct prefix##_ctx *ctx, struct object *alloc,            \
                    type value, u32 *index) {                                  \
    return prefix##_add_from_offset(ctx, alloc, value, ctx->first_free,        \
                                    index);                                    \
  }                                                                            \
                                                                               \
  bool prefix##_reserve(struct prefix##_ctx *ctx, struct object *alloc,        \
                        u32 capacity) {                                        \
    return prefix##_grow(ctx, alloc, capacity);                                \
  }                                                                            \
                                                                               \
  bool prefix##_get(const struct prefix##_ctx *ctx, u32 index, type *value) {  \
    if (index >= ctx->length) {                                                \
      return false;                                                            \
    }                                                                          \
    if (value) {                                                               \
      memcpy(value, &ctx->items[index], sizeof(type));                         \
    }                                                                          \
    return true;                                                               \
  }                                                                            \
                                                                               \
  bool prefix##_is_used(const struct prefix##_ctx *ctx, u32 index) {           \
    if (index >= ctx->length) {                                                \
      return false;                                                            \
    }                                                                          \
    return 0 != (ctx->used[index / 64] & ((u64)1 << (index % 64)));            \
  }                                                                            \
                                                                               \
  bool prefix##_set(struct prefix##_ctx *ctx, struct object *alloc, u32 index, \
                    type value) {                                              \
    if (index >= LIST_MAX_INDEX) {                                             \
      return false;                                                            \
    }                                                                          \
    if (!prefix##_grow(ctx, alloc, index + 1)) {                               \
      return false;                                                            \
    }                                                                          \
    if (index >= ctx->length) {                                                \
      ctx->length = index + 1;                                                 \
    }                                                                          \
    memcpy(ctx->items + index, &value, sizeof(type));                          \
    prefix##_mark(ctx, index);                                                 \
    return true;                                                               \
  }                                                                            \
                                                                               \
  void prefix##_remove(struct prefix##_ctx *ctx, u32 index) {                  \
    if (index >= ctx->capacity) {                                              \
      return;                                                                  \
    }                                                                          \
    prefix##_unmark(ctx, index);                                               \
    memset(ctx->items + index, 0, sizeof(type));                               \
    if (index < ctx->first_free) {                                             \
      ctx->first_free = index;                                                 \
    }                                                                          \
    /* Give back the extent every scan walks, a whole empty word at a */       \
    /* time. Stops at the topmost live entry, so no index below the new */     \
    /* length becomes ungettable. */                                           \
    while (ctx->length > 0) {                                                  \
      u32 last = ctx->length - 1;                                              \
      u32 w = last / 64;                                                       \
      if (0 == ctx->used[w]) {                                                 \
        ctx->length = w * 64;                                                  \
        continue;                                                              \
      }                                                                        \
      if (0 != (ctx->used[w] & ((u64)1 << (last % 64)))) {                     \
        break;                                                                 \
      }                                                                        \
      ctx->length = last;                                                      \
    }                                                                          \
  }                                                                            \
                                                                               \
  bool prefix##_clone(struct prefix##_ctx *ctx,                                \
                      const struct prefix##_ctx *source,                       \
                      struct object *alloc) {                                  \
    prefix##_init(ctx);                                                        \
    if (0 == source->length) {                                                 \
      return true;                                                             \
    }                                                                          \
    if (!prefix##_grow(ctx, alloc, source->length)) {                          \
      prefix##_free(ctx);                                                      \
      return false;                                                            \
    }                                                                          \
    memcpy(ctx->items, source->items, source->length * sizeof(type));          \
    u32 words = prefix##_bitmap_words(source->length);                         \
    memcpy(ctx->used, source->used, words * sizeof(u64));                      \
    ctx->length = source->length;                                              \
    /* Recomputed from the bits just copied rather than carried over from */   \
    /* the source, so the count and the bitmap cannot disagree. */             \
    ctx->entries = 0;                                                          \
    for (u32 w = 0; w < words; w++) {                                          \
      for (u32 b = 0; b < 64; b++) {                                           \
        if (ctx->used[w] & ((u64)1 << b)) {                                    \
          ctx->entries++;                                                      \
        }                                                                      \
      }                                                                        \
    }                                                                          \
    return true;                                                               \
  }                                                                            \
                                                                               \
  u32 prefix##_num_entries(const struct prefix##_ctx *ctx) {                   \
    return ctx->entries;                                                       \
  }                                                                            \
                                                                               \
  u32 prefix##_capacity(const struct prefix##_ctx *ctx) {                      \
    return ctx->capacity;                                                      \
  }

#endif
