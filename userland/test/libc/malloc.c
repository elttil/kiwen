// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "harness.h"

// Either side of every slab class and of the page-rounded large tier.
static const size_t boundaries[] = {
    1,    15,   16,   17,   31,   32,   33,   63,   64,   65,    127,
    128,  129,  159,  160,  161,  255,  256,  257,  1023, 1024,  1025,
    4079, 4080, 4081, 4095, 4096, 4097, 8192, 65536, 1048577,
};
#define BOUNDARY_COUNT (sizeof(boundaries) / sizeof(boundaries[0]))

static unsigned char pattern_byte(uint64_t tag, size_t i) {
  return (unsigned char)((tag * 0x9e3779b1u) ^ (i * 131) ^ (i >> 8));
}

static void fill(unsigned char *p, size_t n, uint64_t tag) {
  for (size_t i = 0; i < n; i++) {
    p[i] = pattern_byte(tag, i);
  }
}

// The first byte that does not match, or n.
static size_t verify(const unsigned char *p, size_t n, uint64_t tag) {
  for (size_t i = 0; i < n; i++) {
    if (p[i] != pattern_byte(tag, i)) {
      return i;
    }
  }
  return n;
}

TEST(malloc_alignment_every_size) {
  enum { SMALL = 1100 };
  void **live = malloc(SMALL * sizeof(void *));
  REQUIRE(live);
  for (size_t s = 1; s <= SMALL; s++) {
    live[s - 1] = malloc(s);
    REQUIRE(live[s - 1]);
    if ((uintptr_t)live[s - 1] % 16) {
      CHECK_MSG(false, "malloc(%zu) = %p", s, live[s - 1]);
      return;
    }
  }
  for (size_t s = 0; s < SMALL; s++) {
    free(live[s]);
  }
  free(live);
  for (size_t s = SMALL; s <= 9000; s += 7) {
    void *p = malloc(s);
    REQUIRE(p);
    CHECK_MSG(0 == (uintptr_t)p % 16, "malloc(%zu) = %p", s, p);
    free(p);
  }
  for (size_t i = 0; i < BOUNDARY_COUNT; i++) {
    void *p = calloc(1, boundaries[i]);
    REQUIRE(p);
    CHECK_MSG(0 == (uintptr_t)p % 16, "calloc(1, %zu) = %p", boundaries[i], p);
    void *q = realloc(p, boundaries[i] * 2 + 1);
    REQUIRE(q);
    CHECK_MSG(0 == (uintptr_t)q % 16, "realloc(, %zu) = %p",
              boundaries[i] * 2 + 1, q);
    free(q);
  }
}

static int by_address(const void *a, const void *b) {
  uintptr_t x = *(const uintptr_t *)a, y = *(const uintptr_t *)b;
  return (x > y) - (x < y);
}

TEST(malloc_tier_boundaries_do_not_overlap) {
  enum { PER_SIZE = 40 };
  struct {
    uintptr_t at;
    size_t size;
  } *blocks = malloc(sizeof(*blocks) * BOUNDARY_COUNT * PER_SIZE);
  REQUIRE(blocks);
  size_t count = 0;
  for (size_t i = 0; i < BOUNDARY_COUNT; i++) {
    for (size_t k = 0; k < PER_SIZE; k++) {
      size_t size = boundaries[i];
      unsigned char *p = malloc(size);
      REQUIRE(p);
      fill(p, size, count);
      blocks[count].at = (uintptr_t)p;
      blocks[count].size = size;
      count++;
    }
  }
  for (size_t i = 0; i < count; i++) {
    size_t at = verify((unsigned char *)blocks[i].at, blocks[i].size, i);
    if (at != blocks[i].size) {
      CHECK_MSG(false, "block %zu (size %zu) corrupted at byte %zu", i,
                blocks[i].size, at);
      return;
    }
  }
  qsort(blocks, count, sizeof(*blocks), by_address);
  for (size_t i = 1; i < count; i++) {
    if (blocks[i - 1].at + blocks[i - 1].size > blocks[i].at) {
      CHECK_MSG(false, "%#lx+%zu overlaps %#lx+%zu",
                (unsigned long)blocks[i - 1].at, blocks[i - 1].size,
                (unsigned long)blocks[i].at, blocks[i].size);
      return;
    }
  }
  for (size_t i = 0; i < count; i++) {
    free((void *)blocks[i].at);
  }
  free(blocks);
}

TEST(realloc_preserves_contents_across_tiers) {
  for (size_t i = 0; i < BOUNDARY_COUNT; i++) {
    for (size_t j = 0; j < BOUNDARY_COUNT; j++) {
      size_t from = boundaries[i], to = boundaries[j];
      unsigned char *p = malloc(from);
      REQUIRE(p);
      fill(p, from, i * 100 + j);
      unsigned char *q = realloc(p, to);
      REQUIRE(q);
      size_t keep = from < to ? from : to;
      size_t at = verify(q, keep, i * 100 + j);
      if (at != keep) {
        CHECK_MSG(false, "realloc %zu -> %zu lost byte %zu", from, to, at);
        free(q);
        return;
      }
      memset(q, 0xa5, to);
      free(q);
    }
  }
}

TEST(realloc_null_free_null_and_zero_size) {
  free(NULL);
  unsigned char *p = realloc(NULL, 100);
  REQUIRE(p);
  fill(p, 100, 1);
  free(p);
  void *a = malloc(0), *b = malloc(0);
  CHECK(!a || !b || a != b);
  free(a);
  free(b);

  unsigned char *grow = NULL;
  for (size_t n = 1; n <= 20000; n += n / 3 + 1) {
    unsigned char *next = realloc(grow, n);
    REQUIRE(next);
    grow = next;
    grow[n - 1] = (unsigned char)n;
  }
  for (size_t n = 1; n <= 20000; n += n / 3 + 1) {
    CHECK_EQ(grow[n - 1], (unsigned char)n);
  }
  free(grow);
}

TEST(calloc_zeroes_reused_memory) {
  for (size_t i = 0; i < BOUNDARY_COUNT; i++) {
    size_t size = boundaries[i];
    for (int round = 0; round < 3; round++) {
      unsigned char *dirty = malloc(size);
      REQUIRE(dirty);
      memset(dirty, 0xff, size);
      free(dirty);
      unsigned char *p = calloc(size, 1);
      REQUIRE(p);
      for (size_t b = 0; b < size; b++) {
        if (p[b]) {
          CHECK_MSG(false, "calloc(%zu, 1) byte %zu is %#x", size, b, p[b]);
          free(p);
          return;
        }
      }
      memset(p, 0xee, size);
      free(p);
    }
  }
  unsigned char *p = calloc(1000, 13);
  REQUIRE(p);
  for (size_t b = 0; b < 13000; b++) {
    if (p[b]) {
      CHECK_MSG(false, "calloc(1000, 13) byte %zu is %#x", b, p[b]);
      break;
    }
  }
  free(p);
}

// Hide values from GCC's allocation warnings.
static size_t hide(size_t n) {
  volatile size_t v = n;
  return v;
}

static void *hide_ptr(void *p) {
  void *volatile v = p;
  return v;
}

TEST(calloc_rejects_multiplication_overflow) {
  CHECK(NULL == calloc(hide(SIZE_MAX / 2 + 2), 2));
  CHECK(NULL == calloc(hide((size_t)1 << 33), hide((size_t)1 << 33)));
  CHECK(NULL == calloc(hide(SIZE_MAX), hide(SIZE_MAX)));
  CHECK(NULL == calloc(3, hide(SIZE_MAX / 3 + 1)));
  unsigned char *p = malloc(32);
  REQUIRE(p);
  fill(p, 32, 5);
  CHECK(NULL == reallocarray(hide_ptr(p), hide((size_t)1 << 40),
                             hide((size_t)1 << 40)));
  CHECK_EQ(verify(p, 32, 5), 32);
  unsigned char *q = reallocarray(hide_ptr(p), 16, 4);
  REQUIRE(q);
  CHECK_EQ(verify(q, 32, 5), 32);
  free(q);
}

TEST(malloc_size_max_returns_null) {
  static const size_t sizes[] = {SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - 15,
                                 SIZE_MAX - 4095, SIZE_MAX / 2 + 1};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    void *p = malloc(hide(sizes[i]));
    CHECK_MSG(NULL == p, "malloc(%#zx) = %p", sizes[i], p);
  }
  unsigned char *small = malloc(16);
  REQUIRE(small);
  void *r = realloc(small, hide(SIZE_MAX - 7));
  CHECK(NULL == r);
  free(r ? r : small);
}

TEST(malloc_unsatisfiable_sets_enomem) {
  errno = 0;
  void *p = malloc(hide((size_t)1 << 50));
  CHECK(NULL == p);
  CHECK_EQ(errno, ENOMEM);
  free(p);
}

TEST(malloc_patterns_survive_interleaved_frees) {
  enum { N = 6000 };
  unsigned char **ptr = calloc(N, sizeof(*ptr));
  size_t *size = calloc(N, sizeof(*size));
  uint64_t *tag = calloc(N, sizeof(*tag));
  REQUIRE(ptr && size && tag);
  uint64_t state = test_seed();
  uint64_t next_tag = 1;
  for (int phase = 0; phase < 4; phase++) {
    for (size_t i = 0; i < N; i++) {
      if (ptr[i]) {
        continue;
      }
      uint64_t r = test_rand(&state);
      size[i] = (r % 8 == 0) ? 1 + r % 9000 : 1 + r % 300;
      ptr[i] = malloc(size[i]);
      REQUIRE(ptr[i]);
      tag[i] = next_tag++;
      fill(ptr[i], size[i], tag[i]);
    }
    for (size_t i = 0; i < N; i++) {
      size_t at = verify(ptr[i], size[i], tag[i]);
      if (at != size[i]) {
        CHECK_MSG(false, "phase %d block %zu (size %zu) corrupted at %zu",
                  phase, i, size[i], at);
        return;
      }
    }
    for (size_t i = phase % 3; i < N; i += 2 + phase) {
      free(ptr[i]);
      ptr[i] = NULL;
    }
  }
  for (size_t i = 0; i < N; i++) {
    free(ptr[i]);
  }
  free(ptr);
  free(size);
  free(tag);
}

TEST(malloc_large_blocks_touched_fully) {
  static const size_t sizes[] = {1u << 20, (8u << 20) + 1, 32u << 20};
  unsigned char *blocks[3];
  for (size_t i = 0; i < 3; i++) {
    blocks[i] = malloc(sizes[i]);
    REQUIRE(blocks[i]);
    CHECK_EQ((uintptr_t)blocks[i] % 16, 0);
    fill(blocks[i], sizes[i], i + 77);
  }
  for (size_t i = 0; i < 3; i++) {
    size_t at = verify(blocks[i], sizes[i], i + 77);
    CHECK_MSG(at == sizes[i], "block of %zu corrupted at %zu", sizes[i], at);
  }
  unsigned char *grown = realloc(blocks[1], 40u << 20);
  REQUIRE(grown);
  size_t at = verify(grown, sizes[1], 78);
  CHECK_MSG(at == sizes[1], "realloc to 40M lost byte %zu", at);
  memset(grown, 1, 40u << 20);
  free(grown);
  free(blocks[0]);
  free(blocks[2]);
}

static void random_workload(uint64_t ops) {
  enum { SLOTS = 512 };
  unsigned char *ptr[SLOTS] = {0};
  size_t size[SLOTS] = {0};
  uint64_t tag[SLOTS] = {0};
  uint64_t state = test_seed() ^ test_instance();
  uint64_t next_tag = 1;
  for (uint64_t op = 0; op < ops; op++) {
    uint64_t r = test_rand(&state);
    size_t i = r % SLOTS;
    size_t want = (r >> 20) % 16 == 0 ? 1 + (r >> 32) % 70000
                                       : 1 + (r >> 32) % 1100;
    if (ptr[i]) {
      size_t at = verify(ptr[i], size[i], tag[i]);
      if (at != size[i]) {
        CHECK_MSG(false, "op %llu slot %zu (size %zu) corrupted at %zu",
                  (unsigned long long)op, i, size[i], at);
        return;
      }
    }
    switch ((r >> 8) % 4) {
    case 0:
    case 1:
      free(ptr[i]);
      ptr[i] = malloc(want);
      REQUIRE(ptr[i]);
      size[i] = want;
      tag[i] = next_tag++;
      fill(ptr[i], want, tag[i]);
      break;
    case 2: {
      unsigned char *q = realloc(ptr[i], want);
      REQUIRE(q);
      size_t keep = size[i] < want ? size[i] : want;
      size_t at = verify(q, keep, tag[i]);
      if (at != keep) {
        CHECK_MSG(false, "op %llu realloc %zu -> %zu lost byte %zu",
                  (unsigned long long)op, size[i], want, at);
        return;
      }
      ptr[i] = q;
      size[i] = want;
      tag[i] = next_tag++;
      fill(q, want, tag[i]);
      break;
    }
    default:
      free(ptr[i]);
      ptr[i] = NULL;
      size[i] = 0;
      break;
    }
  }
  for (size_t i = 0; i < SLOTS; i++) {
    if (ptr[i] && verify(ptr[i], size[i], tag[i]) != size[i]) {
      CHECK_MSG(false, "slot %zu corrupted at the end", i);
    }
    free(ptr[i]);
  }
}

TEST(malloc_random_workload_with_shadow) { random_workload(20000); }

STRESS_TEST(malloc_random_workload_stress) {
  random_workload(test_scale(20000));
}

STRESS_TEST(malloc_slab_class_churn) {
  static const size_t classes[] = {8, 24, 48, 100, 150, 200, 700};
  enum { BURST = 1600 };
  unsigned char **p = malloc(BURST * sizeof(*p));
  REQUIRE(p);
  uint64_t rounds = test_scale(6);
  for (uint64_t r = 0; r < rounds; r++) {
    for (size_t c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
      size_t s = classes[c];
      for (size_t i = 0; i < BURST; i++) {
        p[i] = malloc(s);
        REQUIRE(p[i]);
        fill(p[i], s, i + r);
      }
      for (size_t i = 0; i < BURST; i += 2) {
        free(p[i]);
      }
      for (size_t i = 0; i < BURST; i += 2) {
        p[i] = malloc(s);
        REQUIRE(p[i]);
        fill(p[i], s, i + r);
      }
      for (size_t i = 0; i < BURST; i++) {
        size_t at = verify(p[i], s, i + r);
        if (at != s) {
          CHECK_MSG(false, "class %zu block %zu corrupted at %zu", s, i, at);
          return;
        }
        free(p[i]);
      }
    }
  }
  free(p);
}
