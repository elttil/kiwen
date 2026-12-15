// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <error.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <typedefs.h>
#include <unistd.h>

#include <lock.h>

#define PAGE_SIZE 0x1000

// Held by every entry point that touches the slabs or the large tier;
// realloc() and calloc() take it through them.
static volatile int malloc_lock;

void __malloc_fork_lock(void) {
  __lock(&malloc_lock);
}

void __malloc_fork_unlock(void) {
  __unlock(&malloc_lock);
}

static uintptr_t round_up(uintptr_t n, uintptr_t align) {
  return (n + align - 1) & ~(align - 1);
}

#define MALLOC_JUNK 0xa5
#define FREE_JUNK 0x5a

static void *raw_mmap(size_t length) {
  void *out = NULL;
  if (ERROR_SUCCESS != sa_mmap(NULL, length, PROT_READ | PROT_WRITE,
                               MAP_ANONYMOUS, 0, 0, &out)) {
    return NULL;
  }
  return out;
}

static void raw_munmap(void *addr, size_t length) {
  sa_munmap(addr, length);
}

// A class is a chain of equally-sized chunks.
struct slab {
  u64 *bitmap;
  void *allocation;
  size_t object_size;
  size_t object_count;
  struct slab *next;
};

#define SLAB(s) {.object_size = s}
static struct slab slabs[] = {
    SLAB(16), SLAB(32), SLAB(64), SLAB(128), SLAB(160), SLAB(256), SLAB(1024),
};
#define SLAB_COUNT (sizeof(slabs) / sizeof(slabs[0]))

// A multiple of 64: the bitmap is scanned in whole u64 words.
#define SLAB_CHUNK_OBJECT_COUNT 512

// The bitmap starts empty because MAP_ANONYMOUS pages arrive zero-filled.
static bool slab_chunk_init(struct slab *chunk, size_t object_size) {
  chunk->object_size = object_size;
  chunk->object_count = SLAB_CHUNK_OBJECT_COUNT;
  chunk->next = NULL;

  size_t bitmap_size = (chunk->object_count / 64) * sizeof(u64);
  u64 *bitmap = raw_mmap(bitmap_size);
  if (!bitmap) {
    return false;
  }
  void *allocation = raw_mmap(chunk->object_size * chunk->object_count);
  if (!allocation) {
    raw_munmap(bitmap, bitmap_size);
    return false;
  }
  chunk->bitmap = bitmap;
  chunk->allocation = allocation;
  return true;
}

static bool ensure_slab_init(struct slab *head) {
  if (head->allocation) {
    return true;
  }
  return slab_chunk_init(head, head->object_size);
}

// The chunk header comes from raw_mmap(), never malloc(), which would
// recurse into this class mid-growth.
static struct slab *slab_grow(struct slab *head) {
  struct slab *new_chunk = raw_mmap(sizeof(struct slab));
  if (!new_chunk) {
    return NULL;
  }
  if (!slab_chunk_init(new_chunk, head->object_size)) {
    raw_munmap(new_chunk, sizeof(struct slab));
    return NULL;
  }

  struct slab *tail = head;
  while (tail->next) {
    tail = tail->next;
  }
  tail->next = new_chunk;
  return new_chunk;
}

static void *slab_chunk_alloc(struct slab *chunk) {
  if (!chunk->allocation) {
    return NULL;
  }
  size_t words = chunk->object_count / 64;
  for (size_t i = 0; i < words; i++) {
    if (~(u64)0 == chunk->bitmap[i]) {
      continue;
    }
    for (size_t bit = 0; bit < 64; bit++) {
      if (chunk->bitmap[i] & ((u64)1 << bit)) {
        continue;
      }
      chunk->bitmap[i] |= (u64)1 << bit;
      size_t index = i * 64 + bit;
      return (void *)((uintptr_t)chunk->allocation +
                      index * chunk->object_size);
    }
  }
  return NULL;
}

static void *slab_alloc(struct slab *head) {
  if (!ensure_slab_init(head)) {
    return NULL;
  }
  for (struct slab *chunk = head; chunk; chunk = chunk->next) {
    void *rc = slab_chunk_alloc(chunk);
    if (rc) {
      return rc;
    }
  }
  struct slab *grown = slab_grow(head);
  if (!grown) {
    return NULL;
  }
  return slab_chunk_alloc(grown);
}

static struct slab *find_slab(size_t s) {
  for (size_t i = 0; i < SLAB_COUNT; i++) {
    if (s <= slabs[i].object_size) {
      return &slabs[i];
    }
  }
  return NULL;
}

static struct slab *owning_slab(void *ptr) {
  for (size_t i = 0; i < SLAB_COUNT; i++) {
    for (struct slab *chunk = &slabs[i]; chunk; chunk = chunk->next) {
      if (!chunk->allocation) {
        continue;
      }
      void *end = (void *)((uintptr_t)chunk->allocation +
                           chunk->object_size * chunk->object_count);
      if (ptr >= chunk->allocation && ptr < end) {
        return chunk;
      }
    }
  }
  return NULL;
}

static void slab_free(struct slab *slab, void *ptr) {
  size_t offset = (uintptr_t)ptr - (uintptr_t)slab->allocation;
  sa_assert_check(0 == offset % slab->object_size);
  size_t index = offset / slab->object_size;
  slab->bitmap[index / 64] &= ~((u64)1 << (index % 64));
}

// Padded to 16 so header+1 keeps malloc's max_align_t guarantee: GCC emits
// movaps against 16-byte-aligned fields.
struct large_header {
  size_t size; // usable size, i.e. `size` as passed to large_alloc()
  size_t _pad;
};
_Static_assert(0 == sizeof(struct large_header) % 16,
               "the returned pointer must stay 16-byte aligned");

// Temporary diagnostic
static size_t large_total_mapped_bytes = 0;
static size_t large_total_unmapped_bytes = 0;

static void *large_alloc(size_t size) {
  if (size > SIZE_MAX - sizeof(struct large_header) - (PAGE_SIZE - 1)) {
    return NULL;
  }
  size_t total = round_up(sizeof(struct large_header) + size, PAGE_SIZE);
  struct large_header *header = raw_mmap(total);
  if (!header) {
    return NULL;
  }
  header->size = total - sizeof(struct large_header);
  large_total_mapped_bytes += total;
  return (void *)(header + 1);
}

static void large_free(void *ptr) {
  struct large_header *header = (struct large_header *)ptr - 1;
  size_t total = header->size + sizeof(struct large_header);
  raw_munmap(header, total);
  large_total_unmapped_bytes += total;
}

static size_t large_get_size(void *ptr) {
  return ((struct large_header *)ptr - 1)->size;
}

void *malloc(size_t s) {
  __lock(&malloc_lock);
  size_t size = s ? s : 1;

  void *p = NULL;
  struct slab *slab = find_slab(size);
  if (slab && (p = slab_alloc(slab))) {
    memset(p, MALLOC_JUNK, size);
  } else {
    p = large_alloc(size);
  }
  __unlock(&malloc_lock);
  if (!p) {
    errno = ENOMEM;
  }
  return p;
}

size_t get_mem_size(void *ptr) {
  if (!ptr) {
    return 0;
  }
  __lock(&malloc_lock);
  struct slab *slab = owning_slab(ptr);
  size_t size = slab ? slab->object_size : large_get_size(ptr);
  __unlock(&malloc_lock);
  return size;
}

void free(void *p) {
  if (!p) {
    return;
  }
  __lock(&malloc_lock);
  struct slab *slab = owning_slab(p);
  if (slab) {
    memset(p, FREE_JUNK, slab->object_size);
    slab_free(slab, p);
  } else {
    large_free(p);
  }
  __unlock(&malloc_lock);
}

void *realloc(void *ptr, size_t size) {
  if (!ptr) {
    return malloc(size);
  }
  if (get_mem_size(ptr) >= size) {
    return ptr;
  }

  void *rc = malloc(size);
  if (!rc) {
    return NULL;
  }
  size_t to_copy = min(get_mem_size(ptr), size);
  memcpy(rc, ptr, to_copy);
  free(ptr);
  return rc;
}

// This is sqrt(SIZE_MAX+1), as s1*s2 <= SIZE_MAX
// if both s1 < MUL_NO_OVERFLOW and s2 < MUL_NO_OVERFLOW
#define MUL_NO_OVERFLOW ((size_t)1 << (sizeof(size_t) * 4))

void *reallocarray(void *ptr, size_t nmemb, size_t size) {
  if ((nmemb >= MUL_NO_OVERFLOW || size >= MUL_NO_OVERFLOW) && nmemb > 0 &&
      SIZE_MAX / nmemb < size) {
    errno = ENOMEM;
    return NULL;
  }

  return realloc(ptr, nmemb * size);
}

void *allocarray(size_t nmemb, size_t size) {
  return reallocarray(NULL, nmemb, size);
}

void *calloc(size_t nelem, size_t elsize) {
  void *rc = allocarray(nelem, elsize);
  if (!rc) {
    return NULL;
  }
  memset(rc, 0, nelem * elsize);
  return rc;
}

// Temporary diagnostic
void malloc_debug_stats(size_t *out_slab_used, size_t *out_slab_capacity,
                        size_t *out_large_total_mapped,
                        size_t *out_large_total_unmapped) {
  size_t slab_used = 0, slab_capacity = 0;
  __lock(&malloc_lock);
  for (size_t i = 0; i < SLAB_COUNT; i++) {
    for (struct slab *chunk = &slabs[i]; chunk; chunk = chunk->next) {
      if (!chunk->allocation) {
        continue;
      }
      slab_capacity += chunk->object_size * chunk->object_count;
      size_t words = chunk->object_count / 64;
      for (size_t w = 0; w < words; w++) {
        u64 bits = chunk->bitmap[w];
        size_t set = 0;
        for (int b = 0; b < 64; b++) {
          if (bits & ((u64)1 << b)) {
            set++;
          }
        }
        slab_used += set * chunk->object_size;
      }
    }
  }

  size_t large_mapped = large_total_mapped_bytes;
  size_t large_unmapped = large_total_unmapped_bytes;
  __unlock(&malloc_lock);

  ASSIGN_PTR(out_slab_used, slab_used);
  ASSIGN_PTR(out_slab_capacity, slab_capacity);
  ASSIGN_PTR(out_large_total_mapped, large_mapped);
  ASSIGN_PTR(out_large_total_unmapped, large_unmapped);
}
