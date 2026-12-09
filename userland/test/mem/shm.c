// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mem.h"

static int shm_new(u64 length) {
  int od = -1;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_shm_create(length, &od))) {
    test_check_fail(__FILE__, __LINE__, "shm_create(%llu): %s (%d)",
                    (unsigned long long)length, error_name(e), e);
    test_abort();
  }
  return od;
}

static err_t shm_map(int od, size_t length, size_t offset, void **out) {
  return sa_mmap(NULL, length, MEM_RW, MAP_SHARED, od, offset, out);
}

static char *shm_map_ok(int od, size_t length, size_t offset) {
  void *p = NULL;
  err_t e;
  if (ERROR_SUCCESS != (e = shm_map(od, length, offset, &p))) {
    test_check_fail(__FILE__, __LINE__, "map shm %d (%zu at %zu): %s (%d)",
                    od, length, offset, error_name(e), e);
    test_abort();
  }
  return p;
}

static bool wait_word(volatile u32 *word, u32 want) {
  uint64_t deadline = test_now_ns() + 5000000000ull;
  while (__atomic_load_n(word, __ATOMIC_ACQUIRE) != want) {
    if (test_now_ns() > deadline) {
      return false;
    }
  }
  return true;
}

TEST(shm_fresh_is_zeroed) {
  int od = shm_new(3 * PAGE + 5);
  void *p = NULL;
  CHECK_ERR(shm_map(od, 5 * PAGE, 0, &p), ERROR_INVALID_ARGUMENT);
  char *a = shm_map_ok(od, 4 * PAGE, 0);
  CHECK(mem_all_zero(a, 4 * PAGE));
  close(od);
  CHECK_OK(sa_munmap(a, 4 * PAGE));
}

TEST(shm_read_only_view_refuses_writes) {
  int od = shm_new(PAGE);
  char *rw = shm_map_ok(od, PAGE, 0);
  void *ro = NULL;
  REQUIRE_OK(sa_mmap(NULL, PAGE, PROT_READ, MAP_SHARED, od, 0, &ro));
  rw[7] = 42;
  CHECK_EQ(((volatile char *)ro)[7], 42);
  CHECK_EQ(mem_probe(ro, PAGE, false), MEM_NO_FAULT);
  CHECK_EQ(mem_probe(ro, PAGE, true), MEM_FAULTED);
  CHECK_EQ(mem_probe(rw, PAGE, true), MEM_NO_FAULT);
  close(od);
  CHECK_OK(sa_munmap(ro, PAGE));
  CHECK_OK(sa_munmap(rw, PAGE));
}

TEST(shm_create_refusals) {
  int od = -1;
  CHECK_ERR(sa_shm_create(0, &od), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_shm_create((u64)-1, &od), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_shm_create((u64)0 - PAGE + 1, &od), ERROR_INVALID_ARGUMENT);
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR(sa_shm_create_from(r, PAGE, &od), ERROR_INVALID_OD);
  CHECK_ERR(sa_shm_create_from(-1, PAGE, &od), ERROR_INVALID_OD);
  int shm = shm_new(PAGE);
  CHECK_ERR(sa_shm_create_from(shm, PAGE, &od), ERROR_INVALID_OD);
  close(shm);
  close(r);
  close(w);
}

TEST(shm_two_mappings_alias) {
  int od = shm_new(4 * PAGE);
  u64 *a = (u64 *)shm_map_ok(od, 4 * PAGE, 0);
  u64 *b = (u64 *)shm_map_ok(od, 4 * PAGE, 0);
  CHECK_NE(a, b);
  for (size_t i = 0; i < 4 * PAGE / 8; i += 61) {
    a[i] = i * 0x101;
  }
  for (size_t i = 0; i < 4 * PAGE / 8; i += 61) {
    CHECK_EQ(b[i], i * 0x101);
  }
  b[7] = 0xfeed;
  CHECK_EQ(a[7], 0xfeed);
  CHECK_OK(sa_munmap(a, 4 * PAGE));
  CHECK_EQ(b[7], 0xfeed);
  CHECK_OK(sa_munmap(b, 4 * PAGE));
  close(od);
}

TEST(shm_offset_mappings) {
  int od = shm_new(4 * PAGE);
  char *whole = shm_map_ok(od, 4 * PAGE, 0);
  char *third = shm_map_ok(od, PAGE, 2 * PAGE);
  char *last = shm_map_ok(od, PAGE, 3 * PAGE);
  whole[2 * PAGE + 9] = 'x';
  whole[3 * PAGE] = 'y';
  CHECK_EQ(third[9], 'x');
  CHECK_EQ(last[0], 'y');
  third[PAGE - 1] = 'z';
  CHECK_EQ(whole[3 * PAGE - 1], 'z');
  const struct {
    size_t length;
    size_t offset;
  } refused[] = {
      {2 * PAGE, 3 * PAGE},        {PAGE, 4 * PAGE},
      {PAGE, 100 * PAGE},          {PAGE, PAGE + 1},
      {5 * PAGE, 0},               {PAGE, (size_t)1 << 63},
      {PAGE, (size_t)0 - PAGE},    {(size_t)0 - PAGE, PAGE},
  };
  for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
    void *p = NULL;
    err_t e = shm_map(od, refused[i].length, refused[i].offset, &p);
    CHECK_MSG(ERROR_SUCCESS != e, "length 0x%zx at offset 0x%zx mapped at %p",
              refused[i].length, refused[i].offset, p);
  }
  CHECK_OK(sa_munmap(whole, 4 * PAGE));
  CHECK_OK(sa_munmap(third, PAGE));
  CHECK_OK(sa_munmap(last, PAGE));
  close(od);
}

TEST(shm_contents_persist_without_mappings) {
  int od = shm_new(8 * PAGE);
  char *whole = shm_map_ok(od, 8 * PAGE, 0);
  CHECK(mem_all_zero(whole, 8 * PAGE));
  CHECK_OK(sa_munmap(whole, 8 * PAGE));
  for (int round = 0; round < 50; round++) {
    size_t page = (size_t)round % 8;
    char *p = shm_map_ok(od, PAGE, page * PAGE);
    if (round >= 8) {
      CHECK_EQ(mem_verify(p, PAGE, 300 + page + 8 * (round / 8 - 1)), -1);
    } else {
      CHECK(mem_all_zero(p, PAGE));
    }
    mem_fill(p, PAGE, 300 + page + 8 * (round / 8));
    CHECK_OK(sa_munmap(p, PAGE));
  }
  close(od);
}

TEST(shm_closing_od_keeps_mapping) {
  int od = shm_new(2 * PAGE);
  char *p = shm_map_ok(od, 2 * PAGE, 0);
  close(od);
  mem_fill(p, 2 * PAGE, 77);
  char *churn = mem_map(32 * PAGE);
  memset(churn, 0xff, 32 * PAGE);
  CHECK_EQ(mem_verify(p, 2 * PAGE, 77), -1);
  CHECK_EQ(mem_probe(p, 2 * PAGE, true), MEM_NO_FAULT);
  CHECK_EQ(p[0], 0x5c);
  CHECK_OK(sa_munmap(p, 2 * PAGE));
}

struct shared_ping {
  volatile u32 *flag;
  char *data;
};

static int fork_child(void *arg) {
  struct shared_ping *s = arg;
  if (!wait_word(s->flag, 1)) {
    return 3;
  }
  CHECK_EQ(mem_verify(s->data, PAGE, 5), -1);
  mem_fill(s->data + PAGE, PAGE, 6);
  __atomic_store_n(s->flag, 2, __ATOMIC_RELEASE);
  return 0;
}

TEST(shm_shared_with_forked_child) {
  int od = shm_new(3 * PAGE);
  char *p = shm_map_ok(od, 3 * PAGE, 0);
  struct shared_ping s = {(volatile u32 *)(p + 2 * PAGE), p};
  int child = test_spawn(fork_child, &s);
  mem_fill(p, PAGE, 5);
  __atomic_store_n(s.flag, 1, __ATOMIC_RELEASE);
  CHECK(wait_word(s.flag, 2));
  CHECK_EQ(mem_verify(p + PAGE, PAGE, 6), -1);
  CHECK_EQ(test_wait(child, 10000), 0);
  close(od);
  CHECK_OK(sa_munmap(p, 3 * PAGE));
}

static int receiver_child(void *arg) {
  int reader = *(int *)arg;
  char tag[8];
  u64 len = 0, count = 0;
  int ods[2] = {-1, -1};
  REQUIRE_OK(sa_ipc_recv(reader, tag, sizeof(tag), &len, ods, 2, &count,
                         10000));
  REQUIRE_EQ(count, 1);
  char *p = shm_map_ok(ods[0], 2 * PAGE, 0);
  close(ods[0]);
  CHECK_EQ(mem_verify(p, PAGE, 11), -1);
  volatile u32 *flag = (volatile u32 *)(p + PAGE);
  mem_fill(p + PAGE + 64, PAGE - 64, 12);
  __atomic_store_n(flag, 1, __ATOMIC_RELEASE);
  if (!wait_word(flag, 2)) {
    return 3;
  }
  CHECK_EQ(mem_verify(p, PAGE, 13), -1);
  return 0;
}

TEST(shm_passed_over_channel) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int child = test_spawn(receiver_child, &r);
  close(r);
  int od = shm_new(2 * PAGE);
  char *p = shm_map_ok(od, 2 * PAGE, 0);
  mem_fill(p, PAGE, 11);
  CHECK_OK(sa_ipc_send(w, "shm", 4, &od, 1, NULL, 10000));
  close(od);
  volatile u32 *flag = (volatile u32 *)(p + PAGE);
  CHECK(wait_word(flag, 1));
  CHECK_EQ(mem_verify(p + PAGE + 64, PAGE - 64, 12), -1);
  mem_fill(p, PAGE, 13);
  __atomic_store_n(flag, 2, __ATOMIC_RELEASE);
  CHECK_EQ(test_wait(child, 10000), 0);
  close(w);
  CHECK_OK(sa_munmap(p, 2 * PAGE));
}

static int creator_child(void *arg) {
  int writer = *(int *)arg;
  int od = shm_new(16 * PAGE);
  char *p = shm_map_ok(od, 16 * PAGE, 0);
  mem_fill(p, 16 * PAGE, 21);
  REQUIRE_OK(sa_ipc_send(writer, "x", 1, &od, 1, NULL, 10000));
  return 0;
}

TEST(shm_outlives_its_creator) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_EQ(test_wait(test_spawn(creator_child, &w), 10000), 0);
  close(w);
  char *churn = mem_map(64 * PAGE);
  memset(churn, 0xff, 64 * PAGE);
  char tag[4];
  int od = -1;
  u64 count = 0;
  REQUIRE_OK(sa_ipc_recv(r, tag, sizeof(tag), NULL, &od, 1, &count, 1000));
  REQUIRE_EQ(count, 1);
  char *p = shm_map_ok(od, 16 * PAGE, 0);
  CHECK_EQ(mem_verify(p, 16 * PAGE, 21), -1);
  close(od);
  close(r);
  CHECK_OK(sa_munmap(p, 16 * PAGE));
}

TEST(shm_charged_to_its_allocator) {
  int alloc = mem_mint(ALLOC_TIER_BEST_EFFORT, 64 * MIB, 64);
  int od = -1;
  REQUIRE_OK(sa_shm_create_from(alloc, 256 * PAGE, &od));
  void *p = NULL;
  CHECK_ERR(shm_map(od, 256 * PAGE, 0, &p), ERROR_NO_MEMORY);
  char *a = shm_map_ok(od, 48 * PAGE, 0);
  memset(a, 1, 48 * PAGE);
  CHECK_ERR(shm_map(od, 32 * PAGE, 128 * PAGE, &p), ERROR_NO_MEMORY);
  char *b = shm_map_ok(od, 48 * PAGE, 0);
  CHECK_EQ(b[47 * PAGE], 1);
  CHECK_OK(sa_munmap(a, 48 * PAGE));
  CHECK_OK(sa_munmap(b, 48 * PAGE));
  close(od);
  close(alloc);
}

TEST(shm_partial_munmap_keeps_object_alias) {
  int od = shm_new(6 * PAGE);
  char *a = shm_map_ok(od, 6 * PAGE, 0);
  char *b = shm_map_ok(od, 6 * PAGE, 0);
  close(od);
  CHECK_OK(sa_munmap(a + 2 * PAGE, 2 * PAGE));
  a[0] = 'h';
  a[5 * PAGE] = 't';
  CHECK_EQ(b[0], 'h');
  CHECK_EQ(b[5 * PAGE], 't');
  b[2 * PAGE] = 'm';
  CHECK_EQ(mem_probe(a + 2 * PAGE, 2 * PAGE, false), MEM_FAULTED);
  CHECK_OK(sa_munmap(a, PAGE));
  CHECK_EQ(a[5 * PAGE], 't');
  CHECK_OK(sa_munmap(a, 6 * PAGE));
  CHECK_EQ(b[2 * PAGE], 'm');
  CHECK_EQ(b[5 * PAGE], 't');
  CHECK_OK(sa_munmap(b, 6 * PAGE));
}

static bool page_reads_zero(char *p, size_t page, size_t n) {
  int code = mem_probe(p, PAGE, false);
  if (MEM_NO_FAULT != code) {
    test_check_fail(__FILE__, __LINE__,
                    "page %zu of a fresh shm (first mapped %zu pages) faults "
                    "on read: exit %d",
                    page, n, code);
    return false;
  }
  for (size_t i = 0; i < PAGE; i++) {
    if (p[i]) {
      test_check_fail(__FILE__, __LINE__,
                      "page %zu of a fresh shm (first mapped %zu pages) holds "
                      "0x%02x at byte %zu",
                      page, n, (unsigned char)p[i], i);
      return false;
    }
  }
  return true;
}

// Each round leaves a freed array of frame addresses in the allocator's
// kheap, the size the next shm's frame table is carved from.
TEST(shm_growth_never_exposes_other_frames) {
  for (size_t n = 2; n <= 12; n++) {
    int alloc = mem_mint(ALLOC_TIER_BEST_EFFORT, 64 * MIB, 512);
    int first = -1, second = -1;
    REQUIRE_OK(sa_shm_create_from(alloc, (n + 1) * PAGE, &first));
    char *a = shm_map_ok(first, (n + 1) * PAGE, 0);
    memset(a, 0xc3, (n + 1) * PAGE);
    REQUIRE_OK(sa_shm_create_from(alloc, 4 * n * PAGE, &second));
    char *head = shm_map_ok(second, n * PAGE, 0);
    bool clean = page_reads_zero(head, 0, n);
    for (size_t page = n; page < 4 * n && clean; page++) {
      char *b = shm_map_ok(second, PAGE, page * PAGE);
      clean = page_reads_zero(b, page, n);
      CHECK_OK(sa_munmap(b, PAGE));
    }
    CHECK_OK(sa_munmap(head, n * PAGE));
    CHECK_OK(sa_munmap(a, (n + 1) * PAGE));
    close(second);
    close(first);
    close(alloc);
    if (!clean) {
      break;
    }
  }
}
