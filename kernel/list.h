// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef LIST_H
#define LIST_H
#include <kmalloc.h>
struct object;
#include <stdbool.h>
#include <string.h>
#include <typedefs.h>

// An index-addressed table of `type`; a slot is live by its occupancy bit,
// never by its value. `length` is the bound to iterate to, not the live count
// (num_entries()); `get` fails only past it, and a hole below it reads back
// zeroed. Every call that can grow takes an allocator; NULL never grows.

// Bounds the size arithmetic below, nothing else. A maximum index is
// policy and belongs to whoever owns the table - for the od table that
// is TASK_OD_LIMIT.
#define LIST_MAX_INDEX ((u32)1 << 31)

// Capacity is a multiple of this; 1 makes every add allocate, for the
// allocation-failure sweep. 128 8-byte entries are exactly KHEAP_MAX_OBJECT.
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
  /* Grows to `capacity` now, so a later _add below that cannot fail. */       \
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
  /* The only two places `entries` moves. */                                   \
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
    sa_assert_check(ctx->used[index / 64] & bit);                              \
    ctx->used[index / 64] &= ~bit;                                             \
    ctx->entries--;                                                            \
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
    /* A stray set bit here is a phantom live entry. */                        \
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
    sa_assert_check(index < ctx->length);                                      \
    prefix##_unmark(ctx, index);                                               \
    memset(ctx->items + index, 0, sizeof(type));                               \
    if (index < ctx->first_free) {                                             \
      ctx->first_free = index;                                                 \
    }                                                                          \
    /* Never past a live entry: every index below `length` stays gettable. */  \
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
