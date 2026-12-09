// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mem.h"

static void fill_pages(char *p, size_t pages, u64 seed) {
  for (size_t i = 0; i < pages; i++) {
    mem_fill(p + i * PAGE, PAGE, seed + i);
  }
}

static void check_page(const char *p, size_t page, u64 seed) {
  long at = mem_verify(p + page * PAGE, PAGE, seed + page);
  CHECK_MSG(at < 0, "page %zu differs at byte %ld", page, at);
}

TEST(mmap_anon_zeroed) {
  size_t length = 17 * PAGE + 123;
  char *a = mem_map(length);
  CHECK(mem_all_zero(a, length));
  memset(a, 0xa5, PAGE);
  CHECK(mem_all_zero(a + PAGE, length - PAGE));
  char *b = mem_map(length);
  CHECK(mem_all_zero(b, length));
  CHECK_OK(sa_munmap(a, length));
  CHECK_OK(sa_munmap(b, length));
}

TEST(mmap_reuse_reads_zero) {
  for (int i = 0; i < 16; i++) {
    char *p = mem_map(4 * PAGE);
    memset(p, 0xee, 4 * PAGE);
    REQUIRE_OK(sa_munmap(p, 4 * PAGE));
    void *again = NULL;
    REQUIRE_OK(mem_map_fixed(p, 4 * PAGE, MEM_ANON, &again));
    CHECK_EQ(again, p);
    CHECK(mem_all_zero(p, 4 * PAGE));
    CHECK_OK(sa_munmap(p, 4 * PAGE));
  }
}

TEST(mmap_unaligned_length_covers_last_page) {
  char *p = mem_map(PAGE + 1);
  CHECK_EQ((u64)p % PAGE, 0);
  CHECK_EQ(mem_probe(p + 2 * PAGE - 1, 1, true), MEM_NO_FAULT);
  CHECK_EQ(mem_probe(p + PAGE, PAGE, true), MEM_NO_FAULT);
  p[PAGE] = 1;
  p[2 * PAGE - 1] = 1;
  CHECK_OK(sa_munmap(p, PAGE + 1));
  CHECK_EQ(mem_probe(p + PAGE, 1, false), MEM_FAULTED);
  void *out;
  CHECK_OK(mem_map_fixed(p + PAGE, PAGE, MEM_ANON, &out));
  CHECK_OK(sa_munmap(p + PAGE, PAGE));
}

// Panics the kernel for as long as a zero-length private mapping is accepted.
TEST(mmap_zero_length_refused) {
  void *p = NULL;
  CHECK_ERR(sa_mmap(NULL, 0, MEM_RW, MEM_ANON, -1, 0, &p),
            ERROR_INVALID_ARGUMENT);
}

TEST(mmap_zero_length_refused_fixed_and_shared) {
  void *p = NULL;
  void *at = mem_free_range(PAGE);
  CHECK_ERR(mem_map_fixed(at, 0, MEM_ANON, &p), ERROR_INVALID_ARGUMENT);
  CHECK_NE(sa_mmap(NULL, 0, MEM_RW, MEM_SHARED_ANON, -1, 0, &p),
           ERROR_SUCCESS);
}

TEST(mmap_huge_length_refused) {
  const size_t lengths[] = {
      ALLOC_MAX_RESERVATION + 1, (size_t)1 << 40,  (size_t)1 << 63,
      (size_t)0 - 2 * PAGE,      (size_t)0 - PAGE, (size_t)-1,
  };
  const int flags[] = {MEM_ANON, MEM_SHARED_ANON, MEM_ANON | MAP_FIXED};
  void *at = mem_free_range(PAGE);
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
    for (size_t j = 0; j < sizeof(flags) / sizeof(flags[0]); j++) {
      void *p = NULL;
      void *addr = (flags[j] & MAP_FIXED) ? at : NULL;
      err_t e = sa_mmap(addr, lengths[i], MEM_RW, flags[j], -1, 0, &p);
      CHECK_MSG(ERROR_SUCCESS != e, "length 0x%zx flags 0x%x mapped at %p",
                lengths[i], flags[j], p);
    }
  }
  char *still = mem_map(PAGE);
  still[0] = 1;
  CHECK_OK(sa_munmap(still, PAGE));
}

TEST_CASE(mmap_max_reservation_boundary, 60000, 0) {
  void *p = NULL;
  CHECK_ERR(sa_mmap(NULL, ALLOC_MAX_RESERVATION + PAGE, MEM_RW, MEM_ANON, -1,
                    0, &p),
            ERROR_NO_MEMORY);
  REQUIRE_OK(
      sa_mmap(NULL, ALLOC_MAX_RESERVATION, MEM_RW, MEM_ANON, -1, 0, &p));
  char *c = p;
  c[0] = 1;
  c[ALLOC_MAX_RESERVATION - 1] = 2;
  CHECK_EQ(c[ALLOC_MAX_RESERVATION / 2], 0);
  CHECK_OK(sa_munmap(p, ALLOC_MAX_RESERVATION));
}

TEST(mmap_fixed_never_replaces) {
  char *base = mem_free_range(8 * PAGE);
  char *a = base + 2 * PAGE;
  void *out = NULL;
  REQUIRE_OK(mem_map_fixed(a, 4 * PAGE, MEM_ANON, &out));
  REQUIRE_EQ(out, a);
  fill_pages(a, 4, 1);
  const struct {
    const char *what;
    long first;
    long pages;
  } overlaps[] = {
      {"same range", 2, 4},      {"head overlap", 0, 3},
      {"tail overlap", 5, 2},    {"enclosing", 1, 6},
      {"interior page", 3, 1},   {"last page", 5, 1},
  };
  for (size_t i = 0; i < sizeof(overlaps) / sizeof(overlaps[0]); i++) {
    for (int shared = 0; shared < 2; shared++) {
      out = NULL;
      err_t e = mem_map_fixed(base + overlaps[i].first * PAGE,
                              overlaps[i].pages * PAGE,
                              shared ? MEM_SHARED_ANON : MEM_ANON, &out);
      CHECK_MSG(ERROR_MMAP_INVALID_MAP == e, "%s%s: %s (%d), out %p",
                overlaps[i].what, shared ? " (shared)" : "", error_name(e), e,
                out);
    }
  }
  for (size_t i = 0; i < 4; i++) {
    check_page(a, i, 1);
  }
  CHECK_OK(sa_munmap(a, 4 * PAGE));
}

TEST(mmap_fixed_bounds) {
  void *out = NULL;
  char *free_page = mem_free_range(PAGE);
  const struct {
    const char *what;
    u64 addr;
    u64 length;
    err_t want;
  } refused[] = {
      {"NULL", 0, PAGE, ERROR_INVALID_ARGUMENT},
      {"below the floor", MAP_FIXED_FLOOR - PAGE, PAGE, ERROR_INVALID_ARGUMENT},
      {"across the floor", MAP_FIXED_FLOOR - PAGE, 2 * PAGE,
       ERROR_INVALID_ARGUMENT},
      {"at the limit", MAP_FIXED_LIMIT, PAGE, ERROR_INVALID_ARGUMENT},
      {"across the limit", MAP_FIXED_LIMIT - PAGE, 2 * PAGE,
       ERROR_INVALID_ARGUMENT},
      {"non-canonical", 0x0000800000000000ull, PAGE, ERROR_INVALID_ARGUMENT},
      {"kernel half", 0xffffff8000000000ull, PAGE, ERROR_INVALID_ARGUMENT},
      {"unaligned", (u64)free_page + 1, PAGE, ERROR_INVALID_ARGUMENT},
      {"length wraps", (u64)free_page, (u64)0 - PAGE, ERROR_NO_MEMORY},
  };
  for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
    for (int shared = 0; shared < 2; shared++) {
      out = NULL;
      err_t e = mem_map_fixed((void *)refused[i].addr, refused[i].length,
                              shared ? MEM_SHARED_ANON : MEM_ANON, &out);
      CHECK_MSG(refused[i].want == e, "%s%s: %s (%d), want %s, out %p",
                refused[i].what, shared ? " (shared)" : "", error_name(e), e,
                error_name(refused[i].want), out);
    }
  }

  const u64 edges[] = {MAP_FIXED_FLOOR, MAP_FIXED_LIMIT - PAGE};
  for (size_t i = 0; i < 2; i++) {
    err_t e = mem_map_fixed((void *)edges[i], PAGE, MEM_ANON, &out);
    if (ERROR_MMAP_INVALID_MAP == e) {
      test_note("0x%llx is already mapped", (unsigned long long)edges[i]);
      continue;
    }
    CHECK_MSG(ERROR_SUCCESS == e && (u64)out == edges[i],
              "edge 0x%llx: %s (%d), out %p", (unsigned long long)edges[i],
              error_name(e), e, out);
    if (ERROR_SUCCESS == e) {
      volatile char *c = out;
      c[0] = 1;
      c[PAGE - 1] = 2;
      CHECK_OK(sa_munmap(out, PAGE));
    }
  }
}

TEST(mmap_bad_flags_and_objects) {
  void *p = NULL;
  int shm;
  REQUIRE_OK(sa_shm_create(PAGE, &shm));
  void *at = mem_free_range(PAGE);
  CHECK_ERR(sa_mmap(at, PAGE, MEM_RW, MAP_SHARED | MAP_FIXED, shm, 0, &p),
            ERROR_MMAP_INVALID_FLAGS);
  CHECK_ERR(sa_mmap(NULL, PAGE, MEM_RW, MAP_PRIVATE, shm, 0, &p),
            ERROR_MMAP_INVALID_FLAGS);
  CHECK_ERR(sa_mmap(NULL, PAGE, MEM_RW, MAP_STACK | MAP_SHARED | MAP_ANONYMOUS,
                    -1, 0, &p),
            ERROR_MMAP_INVALID_FLAGS);
  CHECK_ERR(sa_mmap(NULL, PAGE, MEM_RW, MAP_STACK | MAP_ANONYMOUS, -1, 0, &p),
            ERROR_MMAP_INVALID_FLAGS);
  CHECK_ERR(sa_mmap(NULL, PAGE, MEM_RW, MAP_SHARED, -1, 0, &p),
            ERROR_INVALID_OD);
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_NE(sa_mmap(NULL, PAGE, MEM_RW, MAP_SHARED, r, 0, &p), ERROR_SUCCESS);
  CHECK_NE(sa_mmap(NULL, PAGE, MEM_RW, MAP_SHARED, w, 0, &p), ERROR_SUCCESS);
  close(r);
  close(w);
  close(shm);
  CHECK_ERR(sa_mmap(NULL, PAGE, MEM_RW, MAP_SHARED, shm, 0, &p),
            ERROR_INVALID_OD);
}

TEST(mmap_prot_read_write_faults) {
  void *p = NULL;
  REQUIRE_OK(sa_mmap(NULL, PAGE, PROT_READ, MEM_ANON, -1, 0, &p));
  CHECK_EQ(mem_probe(p, PAGE, false), MEM_NO_FAULT);
  CHECK_EQ(mem_probe(p, PAGE, true), MEM_FAULTED);
  CHECK_OK(sa_munmap(p, PAGE));
}

TEST(mmap_prot_none_and_unknown_bits_refused) {
  void *p = NULL;
  CHECK_ERR(sa_mmap(NULL, PAGE, PROT_NONE, MEM_ANON, -1, 0, &p),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_mmap(NULL, PAGE, PROT_READ | (1 << 3), MEM_ANON, -1, 0, &p),
            ERROR_INVALID_ARGUMENT);
  REQUIRE_OK(sa_mmap(NULL, PAGE, PROT_WRITE, MEM_ANON, -1, 0, &p));
  CHECK_EQ(mem_probe(p, PAGE, true), MEM_NO_FAULT);
  CHECK_OK(sa_munmap(p, PAGE));
}

TEST(munmap_then_touch_faults) {
  char *p = mem_map(4 * PAGE);
  memset(p, 1, 4 * PAGE);
  REQUIRE_OK(sa_munmap(p, 4 * PAGE));
  CHECK_EQ(mem_probe(p, 4 * PAGE, false), MEM_FAULTED);
  CHECK_EQ(mem_probe(p + 3 * PAGE, PAGE, true), MEM_FAULTED);
  char *s = mem_map_flags(2 * PAGE, MEM_SHARED_ANON);
  s[0] = 1;
  REQUIRE_OK(sa_munmap(s, 2 * PAGE));
  CHECK_EQ(mem_probe(s, 2 * PAGE, true), MEM_FAULTED);
}

static void check_cut(size_t first, size_t count, int flags) {
  const size_t pages = 8;
  char *p = mem_map_flags(pages * PAGE, flags);
  fill_pages(p, pages, 100);
  REQUIRE_OK(sa_munmap(p + first * PAGE, count * PAGE));
  for (size_t i = 0; i < pages; i++) {
    if (i < first || i >= first + count) {
      check_page(p, i, 100);
    }
  }
  CHECK_EQ(mem_probe(p + first * PAGE, count * PAGE, false), MEM_FAULTED);
  if (first + count < pages) {
    CHECK_EQ(mem_probe(p + (first + count) * PAGE,
                       (pages - first - count) * PAGE, true),
             MEM_NO_FAULT);
  }
  if (first > 0) {
    CHECK_EQ(mem_probe(p, first * PAGE, true), MEM_NO_FAULT);
  }
  void *out = NULL;
  CHECK_OK(mem_map_fixed(p + first * PAGE, count * PAGE, MEM_ANON, &out));
  CHECK(mem_all_zero(p + first * PAGE, count * PAGE));
  CHECK_OK(sa_munmap(p, pages * PAGE));
  CHECK_OK(mem_map_fixed(p, pages * PAGE, MEM_ANON, &out));
  CHECK_OK(sa_munmap(p, pages * PAGE));
}

TEST(munmap_head_cut) {
  check_cut(0, 3, MEM_ANON);
  check_cut(0, 1, MEM_SHARED_ANON);
}

TEST(munmap_tail_cut) {
  check_cut(5, 3, MEM_ANON);
  check_cut(7, 1, MEM_SHARED_ANON);
}

TEST(munmap_middle_split) {
  check_cut(3, 2, MEM_ANON);
  check_cut(1, 6, MEM_ANON);
  check_cut(4, 1, MEM_SHARED_ANON);
}

TEST(munmap_across_adjacent_mappings) {
  char *base = mem_free_range(6 * PAGE);
  void *out;
  for (int i = 0; i < 3; i++) {
    REQUIRE_OK(mem_map_fixed(base + 2 * i * PAGE, 2 * PAGE,
                             i == 1 ? MEM_SHARED_ANON : MEM_ANON, &out));
  }
  fill_pages(base, 6, 7);
  CHECK_OK(sa_munmap(base + PAGE, 4 * PAGE));
  check_page(base, 0, 7);
  check_page(base, 5, 7);
  CHECK_EQ(mem_probe(base + PAGE, 4 * PAGE, false), MEM_FAULTED);
  CHECK_OK(mem_map_fixed(base + PAGE, 4 * PAGE, MEM_ANON, &out));
  CHECK_OK(sa_munmap(base, 6 * PAGE));
  CHECK_ERR(sa_munmap(base, 6 * PAGE), ERROR_MMAP_INVALID_MAP);
}

static char *fork_pieces;

static int pieces_child(void *arg) {
  (void)arg;
  const size_t kept[] = {0, 1, 4, 5, 6, 7, 10, 11, 13, 14, 15};
  for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
    check_page(fork_pieces, kept[i], 40);
  }
  CHECK_OK(sa_munmap(fork_pieces + 5 * PAGE, PAGE));
  memset(fork_pieces, 0x77, PAGE);
  memset(fork_pieces + 15 * PAGE, 0x77, PAGE);
  return 0;
}

TEST(munmap_split_pieces_survive_fork) {
  char *p = fork_pieces = mem_map(16 * PAGE);
  fill_pages(p, 16, 40);
  CHECK_OK(sa_munmap(p + 2 * PAGE, 2 * PAGE));
  CHECK_OK(sa_munmap(p + 8 * PAGE, 2 * PAGE));
  CHECK_OK(sa_munmap(p + 12 * PAGE, PAGE));
  CHECK_EQ(test_wait(test_spawn(pieces_child, NULL), 10000), 0);
  const size_t kept[] = {0, 1, 4, 5, 6, 7, 10, 11, 13, 14, 15};
  for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
    check_page(p, kept[i], 40);
  }
  CHECK_OK(sa_munmap(p + 6 * PAGE, 6 * PAGE));
  check_page(p, 5, 40);
  check_page(p, 13, 40);
  CHECK_OK(sa_munmap(p, 16 * PAGE));
  void *out;
  CHECK_OK(mem_map_fixed(p, 16 * PAGE, MEM_ANON, &out));
  CHECK(mem_all_zero(p, 16 * PAGE));
  CHECK_OK(sa_munmap(p, 16 * PAGE));
}

TEST(munmap_errors) {
  char *p = mem_map(4 * PAGE);
  memset(p, 0x3c, 4 * PAGE);
  char *never = mem_free_range(PAGE);
  CHECK_ERR(sa_munmap(never, PAGE), ERROR_MMAP_INVALID_MAP);
  CHECK_ERR(sa_munmap(p + 1, PAGE), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_munmap(p, 0), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_munmap(p, (size_t)0 - PAGE), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_munmap((void *)(MAP_FIXED_LIMIT - PAGE), 2 * PAGE),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_munmap((void *)0xffffff8000000000ull, PAGE),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_munmap((void *)0x0000800000000000ull, PAGE),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_munmap(NULL, PAGE), ERROR_MMAP_INVALID_MAP);
  CHECK_EQ(p[0], 0x3c);
  CHECK_EQ(p[4 * PAGE - 1], 0x3c);
  CHECK_OK(sa_munmap(p, 4 * PAGE));
  CHECK_ERR(sa_munmap(p, 4 * PAGE), ERROR_MMAP_INVALID_MAP);
  CHECK_ERR(sa_munmap(p + PAGE, PAGE), ERROR_MMAP_INVALID_MAP);
}

TEST(munmap_neighbour_of_a_mapping_is_refused) {
  char *base = mem_free_range(3 * PAGE);
  void *out;
  REQUIRE_OK(mem_map_fixed(base + PAGE, PAGE, MEM_ANON, &out));
  base[PAGE] = 9;
  CHECK_ERR(sa_munmap(base, PAGE), ERROR_MMAP_INVALID_MAP);
  CHECK_ERR(sa_munmap(base + 2 * PAGE, PAGE), ERROR_MMAP_INVALID_MAP);
  CHECK_EQ(base[PAGE], 9);
  CHECK_OK(sa_munmap(base, 3 * PAGE));
  CHECK_EQ(mem_probe(base + PAGE, PAGE, false), MEM_FAULTED);
}

TEST(munmap_unaligned_length_rounds_up) {
  char *p = mem_map(3 * PAGE);
  memset(p, 0x21, 3 * PAGE);
  CHECK_OK(sa_munmap(p, 1));
  CHECK_EQ(mem_probe(p + PAGE - 1, 1, false), MEM_FAULTED);
  CHECK_EQ(p[PAGE], 0x21);
  CHECK_OK(sa_munmap(p + PAGE, PAGE + 1));
  CHECK_EQ(mem_probe(p + 2 * PAGE, PAGE, false), MEM_FAULTED);
}

struct fork_private {
  char *private_pages;
  volatile u32 *sync;
};

static int private_child(void *arg) {
  struct fork_private *f = arg;
  char *p = f->private_pages;
  CHECK_EQ(p[0], 0x11);
  CHECK_EQ(p[PAGE], 0);
  CHECK_EQ(p[2 * PAGE], 0x44);
  p[0] = 0x22;
  p[PAGE] = 0x33;
  p[2 * PAGE] = 0x55;
  uint64_t deadline = test_now_ns() + 5000000000ull;
  while (0 == __atomic_load_n(f->sync, __ATOMIC_ACQUIRE)) {
    if (test_now_ns() > deadline) {
      return 3;
    }
  }
  CHECK_EQ(p[3 * PAGE], 0);
  return 0;
}

TEST(mmap_private_isolated_across_fork) {
  char *p = mem_map(4 * PAGE);
  volatile u32 *sync = mem_map_flags(PAGE, MEM_SHARED_ANON);
  p[0] = 0x11;
  p[2 * PAGE] = 0x44;
  struct fork_private f = {p, sync};
  int child = test_spawn(private_child, &f);
  p[3 * PAGE] = 0x66;
  __atomic_store_n(sync, 1, __ATOMIC_RELEASE);
  CHECK_EQ(test_wait(child, 10000), 0);
  CHECK_EQ(p[0], 0x11);
  CHECK_EQ(p[PAGE], 0);
  CHECK_EQ(p[2 * PAGE], 0x44);
  CHECK_EQ(p[3 * PAGE], 0x66);
}

struct ping {
  volatile u32 *flag;
  volatile u64 *data;
};

static bool wait_flag(volatile u32 *flag, u32 want) {
  uint64_t deadline = test_now_ns() + 5000000000ull;
  while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) != want) {
    if (test_now_ns() > deadline) {
      return false;
    }
  }
  return true;
}

static int shared_child(void *arg) {
  struct ping *s = arg;
  if (!wait_flag(s->flag, 1)) {
    return 3;
  }
  CHECK_EQ(s->data[0], 0x1234);
  CHECK_EQ(s->data[PAGE / 8], 0x5678);
  s->data[1] = 0xabcd;
  s->data[PAGE / 8 + 1] = 0xef01;
  __atomic_store_n(s->flag, 2, __ATOMIC_RELEASE);
  return 0;
}

TEST(mmap_shared_visible_across_fork) {
  u64 *data = mem_map_flags(2 * PAGE, MEM_SHARED_ANON);
  struct ping s = {(volatile u32 *)&data[PAGE / 8 + 100], data};
  int child = test_spawn(shared_child, &s);
  data[0] = 0x1234;
  data[PAGE / 8] = 0x5678;
  __atomic_store_n(s.flag, 1, __ATOMIC_RELEASE);
  CHECK(wait_flag(s.flag, 2));
  CHECK_EQ(data[1], 0xabcd);
  CHECK_EQ(data[PAGE / 8 + 1], 0xef01);
  CHECK_EQ(test_wait(child, 10000), 0);
}

struct outlive {
  volatile u32 *sync;
  u64 *shared;
};

static int outlive_child(void *arg) {
  struct outlive *o = arg;
  __atomic_store_n(o->sync, 1, __ATOMIC_RELEASE);
  if (!wait_flag(o->sync, 2)) {
    return 3;
  }
  for (size_t i = 0; i < 4 * PAGE / 8; i++) {
    CHECK_MSG(o->shared[i] == i * 3, "word %zu", i);
  }
  for (size_t i = 0; i < 4 * PAGE / 8; i++) {
    o->shared[i] = ~i;
  }
  for (size_t i = 0; i < 4 * PAGE / 8; i++) {
    CHECK_MSG(o->shared[i] == ~i, "word %zu after rewrite", i);
  }
  return 0;
}

TEST(mmap_shared_outlives_other_side_unmapping) {
  volatile u32 *sync = mem_map_flags(PAGE, MEM_SHARED_ANON);
  u64 *shared = mem_map_flags(4 * PAGE, MEM_SHARED_ANON);
  for (size_t i = 0; i < 4 * PAGE / 8; i++) {
    shared[i] = i * 3;
  }
  struct outlive o = {sync, shared};
  int child = test_spawn(outlive_child, &o);
  CHECK(wait_flag(sync, 1));
  CHECK_OK(sa_munmap(shared, 4 * PAGE));
  char *churn = mem_map(64 * PAGE);
  memset(churn, 0xff, 64 * PAGE);
  __atomic_store_n(sync, 2, __ATOMIC_RELEASE);
  CHECK_EQ(test_wait(child, 10000), 0);
}

static int data_word = 1;
static int bss_word;
static const char rodata_word[] = "kept";

struct sweep {
  volatile char *kept;
  volatile char *dropped;
  bool drop_everything;
  int extra_copies;
};

static int sweep_child(void *arg) {
  struct sweep *s = arg;
  int local = 0;
  if (ERROR_SUCCESS != sa_signal_dispatch(NULL)) {
    return 60;
  }
  void *keep[MUNMAP_KEEP_MAX];
  u64 n = 0;
  if (!s->drop_everything) {
    keep[n++] = (void *)&sweep_child;
    keep[n++] = (void *)&mem_raw_exit;
    keep[n++] = (void *)syscall;
    keep[n++] = &data_word;
    keep[n++] = &bss_word;
    keep[n++] = (void *)rodata_word;
    keep[n++] = &local;
    keep[n++] = (void *)s;
    keep[n++] = (void *)s->kept;
    for (int i = 0; i < s->extra_copies; i++) {
      keep[n++] = (void *)s->kept;
    }
  }
  err_t e = syscall(SYS_MUNMAP_ALL_EXCEPT, (u64)keep, n, 0, 0, 0);
  if (ERROR_SUCCESS != e) {
    mem_raw_exit(61);
  }
  if (0x77 != s->kept[0] || 0x77 != s->kept[2 * PAGE - 1] ||
      1 != data_word || 'k' != rodata_word[0]) {
    mem_raw_exit(62);
  }
  if (!s->dropped) {
    mem_raw_exit(42);
  }
  (void)*s->dropped;
  mem_raw_exit(43);
}

TEST(munmap_all_except_keeps_only_the_listed) {
  char *kept = mem_map(2 * PAGE);
  char *dropped = mem_map(PAGE);
  memset(kept, 0x77, 2 * PAGE);
  memset(dropped, 0x66, PAGE);
  bss_word = data_word;
  struct sweep s = {kept, NULL, false, 0};
  CHECK_EQ(test_wait(test_spawn(sweep_child, &s), 10000), 42);
  s.dropped = dropped;
  CHECK_EQ(test_wait(test_spawn(sweep_child, &s), 10000), MEM_FAULTED);
  s.dropped = NULL;
  s.extra_copies = MUNMAP_KEEP_MAX - 9;
  CHECK_EQ(test_wait(test_spawn(sweep_child, &s), 10000), 42);
  CHECK_EQ(kept[0], 0x77);
  CHECK_EQ(dropped[0], 0x66);
}

TEST(munmap_all_except_nothing_kept_kills_only_the_caller) {
  char *kept = mem_map(2 * PAGE);
  memset(kept, 0x77, 2 * PAGE);
  struct sweep s = {kept, NULL, true, 0};
  CHECK_EQ(test_wait(test_spawn(sweep_child, &s), 10000), MEM_FAULTED);
  CHECK_EQ(kept[0], 0x77);
}

TEST(munmap_all_except_refusals_unmap_nothing) {
  char *kept = mem_map(PAGE);
  char *other = mem_map(PAGE);
  kept[0] = 1;
  other[0] = 2;
  void *bogus[] = {kept, mem_free_range(PAGE)};
  CHECK_ERR(sa_munmap_all_except(bogus, 2), ERROR_MMAP_INVALID_MAP);
  void *many[MUNMAP_KEEP_MAX + 1];
  for (size_t i = 0; i < MUNMAP_KEEP_MAX + 1; i++) {
    many[i] = kept;
  }
  CHECK_ERR(sa_munmap_all_except(many, MUNMAP_KEEP_MAX + 1),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_munmap_all_except(many, (u64)1 << 62), ERROR_INVALID_ARGUMENT);
  struct mem_thread t;
  REQUIRE(mem_thread_start(&t));
  CHECK_ERR(sa_munmap_all_except(many, 1), ERROR_OPERATION_NOT_SUPPORTED);
  mem_thread_stop(&t);
  CHECK_EQ(kept[0], 1);
  CHECK_EQ(other[0], 2);
}

TEST(mmap_addresses_in_bounds_and_disjoint) {
  enum { COUNT = 64 };
  char *maps[COUNT];
  size_t lengths[COUNT];
  uint64_t rng = test_seed();
  for (int i = 0; i < COUNT; i++) {
    lengths[i] = (1 + test_rand(&rng) % 32) * PAGE - test_rand(&rng) % 64;
    maps[i] = mem_map_flags(lengths[i], (i % 4) ? MEM_ANON : MEM_SHARED_ANON);
    u64 a = (u64)maps[i];
    CHECK_EQ(a % PAGE, 0);
    CHECK_GE(a, MAP_FIXED_FLOOR);
    CHECK_LE(a + lengths[i], MAP_FIXED_LIMIT);
  }
  for (int i = 0; i < COUNT; i++) {
    for (int j = i + 1; j < COUNT; j++) {
      u64 a = (u64)maps[i], b = (u64)maps[j];
      bool overlap = a < b + lengths[j] && b < a + lengths[i];
      CHECK_MSG(!overlap, "mapping %d at %p overlaps %d at %p", i, maps[i], j,
                maps[j]);
    }
  }
  for (int i = 0; i < COUNT; i++) {
    mem_fill(maps[i], lengths[i], 1000 + i);
  }
  for (int i = 0; i < COUNT; i++) {
    CHECK_EQ(mem_verify(maps[i], lengths[i], 1000 + i), -1);
    CHECK_OK(sa_munmap(maps[i], lengths[i]));
  }
}

struct remap {
  volatile char *page;
  volatile u32 gen;
  volatile u32 seen_gen;
  volatile char seen;
};

static void remap_reader(void *arg) {
  struct remap *r = arg;
  u32 last = 0;
  for (;;) {
    u32 g = __atomic_load_n(&r->gen, __ATOMIC_ACQUIRE);
    if (g == last) {
      continue;
    }
    if (UINT32_MAX == g) {
      break;
    }
    r->seen = *r->page;
    last = g;
    __atomic_store_n(&r->seen_gen, g, __ATOMIC_RELEASE);
  }
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

TEST(mmap_remap_visible_to_sibling_thread) {
  struct remap r = {0};
  char *p = mem_map(PAGE);
  p[0] = 1;
  r.page = p;
  struct mem_thread t;
  REQUIRE(mem_thread_start_fn(&t, remap_reader, &r));
  u32 rounds = (u32)test_scale(200);
  for (u32 g = 1; g <= rounds; g++) {
    char want = (char)(g * 7 + 1);
    if (g > 1) {
      REQUIRE_OK(sa_munmap(p, PAGE));
      void *out;
      REQUIRE_OK(mem_map_fixed(p, PAGE, MEM_ANON, &out));
    }
    p[0] = want;
    __atomic_store_n(&r.gen, g, __ATOMIC_RELEASE);
    uint64_t deadline = test_now_ns() + 5000000000ull;
    while (__atomic_load_n(&r.seen_gen, __ATOMIC_ACQUIRE) != g &&
           test_now_ns() < deadline) {
    }
    REQUIRE_EQ(r.seen_gen, g);
    CHECK_MSG(r.seen == want, "round %u: sibling read %d, want %d", g,
              r.seen, want);
    if (test_failures()) {
      break;
    }
  }
  __atomic_store_n(&r.gen, UINT32_MAX, __ATOMIC_RELEASE);
  mem_thread_join(&t);
}

TEST(mmap_lazy_mapping_is_cheap) {
  struct usage_process before, during, after;
  if (!mem_self_usage(&before)) {
    test_skip("no usage snapshot");
  }
  size_t length = 64 * MIB;
  char *p = mem_map(length);
  for (size_t i = 0; i < 16; i++) {
    p[i * (length / 16)] = 1;
  }
  REQUIRE(mem_self_usage(&during));
  CHECK_GE(during.private_frames, before.private_frames + 16);
  CHECK_LE(during.private_frames, before.private_frames + 16 + 32);
  CHECK_GE(during.virtual_pages, before.virtual_pages + length / PAGE);
  CHECK_OK(sa_munmap(p, length));
  REQUIRE(mem_self_usage(&after));
  CHECK_LE(after.private_frames, before.private_frames + 8);
  CHECK_LE(after.virtual_pages, before.virtual_pages + 8);
}

TEST(munmap_returns_frames) {
  struct usage_process before, during, after;
  if (!mem_self_usage(&before)) {
    test_skip("no usage snapshot");
  }
  size_t length = 8 * MIB;
  char *p = mem_map(length);
  memset(p, 0x5a, length);
  char *s = mem_map_flags(2 * MIB, MEM_SHARED_ANON);
  memset(s, 0x5a, 2 * MIB);
  REQUIRE(mem_self_usage(&during));
  CHECK_GE(during.private_frames, before.private_frames + length / PAGE);
  CHECK_GE(during.shared_frames, before.shared_frames + 2 * MIB / PAGE);
  CHECK_OK(sa_munmap(p, length));
  CHECK_OK(sa_munmap(s, 2 * MIB));
  REQUIRE(mem_self_usage(&after));
  CHECK_LE(after.private_frames, before.private_frames + 8);
  CHECK_LE(after.shared_frames, before.shared_frames);
}

static void map_touch_unmap(int count) {
  for (int i = 0; i < count; i++) {
    char *p = mem_map(2 * PAGE);
    p[0] = 1;
    p[PAGE] = 1;
    REQUIRE_OK(sa_munmap(p, 2 * PAGE));
  }
}

// Page tables are pooled, so the first round may grow the pool; later
// rounds at random addresses must not.
TEST_CASE(munmap_reclaims_page_tables, 60000, TEST_NO_STRESS | TEST_SERIAL) {
  struct usage_system before, after;
  if (!mem_system_usage(&before)) {
    test_skip("no system-info object");
  }
  map_touch_unmap(4000);
  REQUIRE(mem_system_usage(&before));
  map_touch_unmap(12000);
  REQUIRE(mem_system_usage(&after));
  CHECK_LE(after.page_table_bytes, before.page_table_bytes + 64 * 1024);
  CHECK_LE((int64_t)before.free_frames - (int64_t)after.free_frames, 64);
}

#define BURST_MAPS 3000

static void *burst[BURST_MAPS];

static bool map_burst(void) {
  for (int i = 0; i < BURST_MAPS; i++) {
    if (ERROR_SUCCESS !=
        sa_mmap(NULL, 2 * PAGE, MEM_RW, MAP_ANONYMOUS, 0, 0, &burst[i])) {
      test_note("mmap %d of the burst failed", i);
      for (int j = 0; j < i; j++) {
        UNUSED(sa_munmap(burst[j], 2 * PAGE));
      }
      return false;
    }
    ((char *)burst[i])[0] = 1;
  }
  return true;
}

static void unmap_burst(void) {
  for (int i = 0; i < BURST_MAPS; i++) {
    REQUIRE_OK(sa_munmap(burst[i], 2 * PAGE));
  }
}

static bool burst_in_child(void) {
  pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (0 == pid) {
    mem_raw_exit(map_burst() ? 0 : 1);
  }
  int status = 0;
  REQUIRE(pid == waitpid(pid, &status, 0));
  return WIFEXITED(status) && 0 == WEXITSTATUS(status);
}

// More tables freed at once than the pool keeps backed. The pool settles a
// few hundred KB above the first round; a slot lost per burst is megabytes.
static void check_bursts(bool by_exit) {
  struct usage_system first, now;
  if (!mem_system_usage(&first)) {
    test_skip("no system-info object");
  }
  for (int round = 0; round < 16; round++) {
    if (by_exit) {
      REQUIRE(burst_in_child());
    } else {
      REQUIRE(map_burst());
      unmap_burst();
    }
    REQUIRE(mem_system_usage(&now));
    if (0 == round) {
      first = now;
    }
  }
  CHECK_LE(now.page_table_bytes, first.page_table_bytes + MIB);
}

TEST_CASE(munmap_burst_reuses_page_tables, 120000,
          TEST_NO_STRESS | TEST_SERIAL) {
  check_bursts(false);
}

TEST_CASE(exit_burst_reuses_page_tables, 120000,
          TEST_NO_STRESS | TEST_SERIAL) {
  check_bursts(true);
}
