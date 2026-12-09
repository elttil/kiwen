// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <string.h>
#include <sys/shm.h>
#include <unistd.h>

#include "mem.h"

static int cmp_u64(const void *a, const void *b) {
  u64 x = *(const u64 *)a, y = *(const u64 *)b;
  return x < y ? -1 : x > y;
}

static u64 median(u64 *v, size_t n) {
  qsort(v, n, sizeof(*v), cmp_u64);
  return v[n / 2];
}

TEST_CASE(perf_first_touch_fault, 30000, TEST_NO_STRESS) {
  size_t length = 16 * MIB;
  volatile char *p = mem_map(length);
  u64 start = test_now_ns();
  for (size_t off = 0; off < length; off += PAGE) {
    p[off] = 1;
  }
  u64 elapsed = test_now_ns() - start;
  test_metric("first_touch_fault_ns", (int64_t)(elapsed / (length / PAGE)));
  start = test_now_ns();
  for (size_t off = 0; off < length; off += PAGE) {
    p[off] = 2;
  }
  u64 warm = test_now_ns() - start;
  test_metric("touch_backed_page_ns", (int64_t)(warm / (length / PAGE)));
  CHECK_OK(sa_munmap((void *)p, length));
}

TEST_CASE(perf_mmap_munmap, 30000, TEST_NO_STRESS) {
  enum { N = 2000 };
  u64 start = test_now_ns();
  for (int i = 0; i < N; i++) {
    void *p = mem_map(PAGE);
    REQUIRE_OK(sa_munmap(p, PAGE));
  }
  test_metric("mmap_munmap_4k_ns", (int64_t)((test_now_ns() - start) / N));

  start = test_now_ns();
  for (int i = 0; i < N; i++) {
    char *p = mem_map(PAGE);
    p[0] = 1;
    REQUIRE_OK(sa_munmap(p, PAGE));
  }
  test_metric("mmap_touch_munmap_4k_ns",
              (int64_t)((test_now_ns() - start) / N));

  enum { BIG = 20 };
  u64 total = 0, unmap = 0;
  for (int i = 0; i < BIG; i++) {
    u64 t0 = test_now_ns();
    char *p = mem_map(2 * MIB);
    for (size_t off = 0; off < 2 * MIB; off += PAGE) {
      p[off] = 1;
    }
    u64 t1 = test_now_ns();
    REQUIRE_OK(sa_munmap(p, 2 * MIB));
    u64 t2 = test_now_ns();
    total += t2 - t0;
    unmap += t2 - t1;
  }
  test_metric("mmap_touch_munmap_2m_ns", (int64_t)(total / BIG));
  test_metric("munmap_2m_touched_ns", (int64_t)(unmap / BIG));

  start = test_now_ns();
  for (int i = 0; i < BIG; i++) {
    void *p = mem_map(64 * MIB);
    REQUIRE_OK(sa_munmap(p, 64 * MIB));
  }
  test_metric("mmap_munmap_64m_lazy_ns",
              (int64_t)((test_now_ns() - start) / BIG));
}

TEST_CASE(perf_shm_map_unmap, 30000, TEST_NO_STRESS) {
  int od = -1;
  REQUIRE_OK(sa_shm_create(16 * PAGE, &od));
  enum { N = 1000 };
  u64 start = test_now_ns();
  for (int i = 0; i < N; i++) {
    void *p = NULL;
    REQUIRE_OK(sa_mmap(NULL, 16 * PAGE, MEM_RW, MAP_SHARED, od, 0, &p));
    REQUIRE_OK(sa_munmap(p, 16 * PAGE));
  }
  test_metric("shm_map_unmap_64k_ns", (int64_t)((test_now_ns() - start) / N));
  close(od);
}

static u64 time_pairs(int pairs) {
  u64 start = test_now_ns();
  for (int i = 0; i < pairs; i++) {
    void *p = NULL;
    if (ERROR_SUCCESS !=
        sa_mmap(NULL, PAGE, MEM_RW, MEM_ANON, -1, 0, &p)) {
      return 0;
    }
    UNUSED(sa_munmap(p, PAGE));
  }
  return test_now_ns() - start;
}

TEST_CASE(perf_mmap_cost_does_not_grow_with_use, 120000,
          TEST_NO_STRESS | TEST_SERIAL) {
  enum { BATCHES = 50, PAIRS = 1000, EDGE = 5 };
  void *live[32];
  for (int i = 0; i < 32; i++) {
    live[i] = mem_map(PAGE);
  }
  u64 times[BATCHES];
  for (int b = 0; b < BATCHES; b++) {
    times[b] = time_pairs(PAIRS);
    REQUIRE(times[b] > 0);
    if (b % 10 == 5) {
      int victim = b % 32;
      REQUIRE_OK(sa_munmap(live[victim], PAGE));
      live[victim] = mem_map(PAGE);
    }
  }
  u64 early[EDGE], late[EDGE];
  memcpy(early, times, sizeof(early));
  memcpy(late, times + BATCHES - EDGE, sizeof(late));
  u64 first = median(early, EDGE), last = median(late, EDGE);
  test_note("batch of %d pairs: %llu ns early, %llu ns late", PAIRS,
            (unsigned long long)first, (unsigned long long)last);
  CHECK_LT(last, 3 * first);
  for (int i = 0; i < 32; i++) {
    CHECK_OK(sa_munmap(live[i], PAGE));
  }
}

static u64 time_faults(char *p, size_t pages) {
  u64 start = test_now_ns();
  for (size_t i = 0; i < pages; i++) {
    p[i * PAGE] = 1;
  }
  return (test_now_ns() - start) / pages;
}

TEST_CASE(perf_fault_cost_does_not_grow_with_live_mappings, 60000,
          TEST_NO_STRESS | TEST_SERIAL) {
  enum { PAGES = 512, MANY = 2000 };
  u64 alone[5], crowded[5];
  for (int r = 0; r < 5; r++) {
    char *p = mem_map(PAGES * PAGE);
    alone[r] = time_faults(p, PAGES);
    REQUIRE_OK(sa_munmap(p, PAGES * PAGE));
  }
  void **others = malloc(MANY * sizeof(void *));
  REQUIRE(others);
  for (int i = 0; i < MANY; i++) {
    others[i] = mem_map(PAGE);
  }
  for (int r = 0; r < 5; r++) {
    char *p = mem_map(PAGES * PAGE);
    crowded[r] = time_faults(p, PAGES);
    REQUIRE_OK(sa_munmap(p, PAGES * PAGE));
  }
  u64 a = median(alone, 5), c = median(crowded, 5);
  test_note("fault: %llu ns alone, %llu ns beside %d mappings",
            (unsigned long long)a, (unsigned long long)c, MANY);
  test_metric("fault_beside_2000_mappings_ns", (int64_t)c);
  CHECK_LT(c, 10 * a);
  for (int i = 0; i < MANY; i++) {
    CHECK_OK(sa_munmap(others[i], PAGE));
  }
  free(others);
}
