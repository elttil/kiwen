// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mem.h"

#define BE ALLOC_TIER_BEST_EFFORT
#define RESERVED ALLOC_TIER_RESERVED
#define NONE ALLOC_NO_LIMIT

static int mint_from(int parent, u64 tier, u64 limit) {
  int od = -1;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_alloc_mint(parent, tier, limit, &od))) {
    test_check_fail(
        __FILE__, __LINE__, "mint from %d (tier %llu, %llu): %s (%d)", parent,
        (unsigned long long)tier, (unsigned long long)limit, error_name(e), e);
    test_abort();
  }
  return od;
}

static err_t try_mint(int parent, u64 tier, u64 limit) {
  int od = -1;
  err_t e = sa_alloc_mint(parent, tier, limit, &od);
  if (ERROR_SUCCESS == e) {
    close(od);
  }
  return e;
}

static err_t try_map(int alloc, size_t length, void **out) {
  return sa_mmap_from(alloc, NULL, length, MEM_RW, MEM_ANON, -1, 0, out);
}

static err_t commit_page(void *page) {
  return syscall(SYS_UPTIME, (u64)page, 0, 0, 0, 0);
}

// Commits the pages from `v` in order until one is refused or `max` are,
// and returns how many were.
static size_t commit_pages(void *v, size_t max, err_t *why) {
  size_t n = 0;
  *why = ERROR_SUCCESS;
  for (; n < max; n++) {
    err_t e = commit_page((char *)v + n * PAGE);
    if (ERROR_SUCCESS != e) {
      *why = e;
      break;
    }
  }
  return n;
}

static size_t commit_until_refused(int a, err_t *why) {
  void *v = NULL;
  REQUIRE_OK(try_map(a, MIB, &v));
  size_t n = commit_pages(v, MIB / PAGE, why);
  CHECK_OK(sa_munmap(v, MIB));
  return n;
}

TEST(alloc_mint_refusals) {
  int self = sa_default_allocator();
  int od = -1;
  CHECK_ERR(sa_alloc_mint(self, 2, 16, &od), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_alloc_mint(self, (u64)-1, 16, &od), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_alloc_mint(self, RESERVED, NONE, &od), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_alloc_mint(self, RESERVED, ALLOC_MAX_RESERVE_FRAMES + 1, &od),
            ERROR_INVALID_ARGUMENT);
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  CHECK_ERR(sa_alloc_mint(r, BE, 16, &od), ERROR_INVALID_OD);
  CHECK_ERR(sa_alloc_mint(-1, BE, 16, &od), ERROR_INVALID_OD);
  int a = mem_mint(BE, 16);
  close(a);
  CHECK_ERR(sa_alloc_mint(a, BE, 1, &od), ERROR_INVALID_OD);
  close(r);
  close(w);
}

TEST(alloc_mint_never_widens) {
  int p = mem_mint(BE, 256);
  CHECK_ERR(try_mint(p, BE, 257), ERROR_NO_MEMORY);
  CHECK_ERR(try_mint(p, BE, NONE), ERROR_NO_MEMORY);
  int c = mint_from(p, BE, 256);
  CHECK_OK(try_mint(p, BE, 256));
  CHECK_OK(sa_alloc_reduce(c, 100));
  CHECK_ERR(try_mint(c, BE, 101), ERROR_NO_MEMORY);
  CHECK_OK(try_mint(c, BE, 100));
  close(c);
  close(p);
}

TEST(alloc_children_share_the_parent_budget) {
  int p = mem_mint(BE, 1000);
  int c1 = mint_from(p, BE, 600);
  int c2 = mint_from(p, BE, 600);
  void *v1 = NULL;
  void *v2 = NULL;
  REQUIRE_OK(try_map(c1, 4 * MIB, &v1));
  REQUIRE_OK(try_map(c2, 4 * MIB, &v2));
  err_t why;
  size_t n1 = commit_pages(v1, 4 * MIB / PAGE, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_GE(n1, 580);
  CHECK_LE(n1, 600);
  size_t n2 = commit_pages(v2, 4 * MIB / PAGE, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_GE(n2, 360);
  CHECK_LE(n2, 1000 - n1);
  CHECK_OK(sa_munmap(v1, 4 * MIB));
  n2 += commit_pages((char *)v2 + n2 * PAGE, 4 * MIB / PAGE - n2, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_GE(n2, 580);
  CHECK_LE(n2, 600);
  CHECK_OK(sa_munmap(v2, 4 * MIB));
  close(c1);
  close(c2);
  close(p);
}

TEST(alloc_mint_and_close_round_trip) {
  int p = mem_mint(BE, 512);
  uint64_t n = test_scale(2000);
  for (uint64_t i = 0; i < n; i++) {
    int c = -1;
    err_t e = sa_alloc_mint(p, i % 2 ? RESERVED : BE, i % 2 ? 64 : 448, &c);
    if (ERROR_SUCCESS != e) {
      test_check_fail(__FILE__, __LINE__, "mint %llu: %s (%d)",
                      (unsigned long long)i, error_name(e), e);
      break;
    }
    close(c);
  }
  close(p);
}

TEST(alloc_closed_minter_still_charges_up) {
  int p = mem_mint(BE, 256);
  int c = mint_from(p, BE, 128);
  int g = mint_from(c, BE, 64);
  close(c);
  void *v = NULL;
  REQUIRE_OK(try_map(g, MIB, &v));
  err_t why;
  size_t used = commit_pages(v, MIB / PAGE, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_GE(used, 50);
  CHECK_LE(used, 64);
  CHECK_LE(commit_until_refused(p, &why), 256 - used);
  CHECK_OK(sa_munmap(v, MIB));
  close(g);
  CHECK_GE(commit_until_refused(p, &why), 240);
  close(p);
}

TEST(alloc_charges_return_after_munmap) {
  int a = mem_mint(BE, 300);
  uint64_t n = test_scale(200);
  for (uint64_t i = 0; i < n; i++) {
    void *v = NULL;
    err_t e = try_map(a, MIB, &v);
    if (ERROR_SUCCESS != e) {
      test_check_fail(__FILE__, __LINE__, "round %llu: %s (%d)",
                      (unsigned long long)i, error_name(e), e);
      break;
    }
    char *p = v;
    for (size_t off = 0; off < MIB; off += PAGE) {
      p[off] = (char)i;
    }
    switch (i % 3) {
    case 0:
      CHECK_OK(sa_munmap(p, MIB));
      break;
    case 1:
      CHECK_OK(sa_munmap(p + 64 * PAGE, 64 * PAGE));
      CHECK_OK(sa_munmap(p, 16 * PAGE));
      CHECK_OK(sa_munmap(p + 240 * PAGE, 16 * PAGE));
      CHECK_OK(sa_munmap(p, MIB));
      break;
    default:
      for (size_t off = 0; off < MIB; off += 32 * PAGE) {
        CHECK_OK(sa_munmap(p + off, 32 * PAGE));
      }
      break;
    }
  }
  close(a);
}

static int resident_child(void *arg) {
  int a = *(int *)arg;
  void *v = NULL;
  if (ERROR_SUCCESS != try_map(a, 4 * MIB, &v)) {
    return 70;
  }
  return mem_touch_here(v, 4 * MIB);
}

TEST(alloc_resident_limit_faults_the_toucher) {
  int a = mem_mint(BE, 64);
  CHECK_EQ(test_wait(test_spawn(resident_child, &a), 20000), MEM_FAULTED);
  void *v = NULL;
  REQUIRE_OK(try_map(a, 4 * MIB, &v));
  char *p = v;
  for (size_t i = 0; i < 32; i++) {
    p[i * PAGE] = 1;
  }
  CHECK_OK(sa_munmap(v, 4 * MIB));
  close(a);
}

TEST(alloc_resident_exhaustion_is_an_error_in_syscalls) {
  int a = mem_mint(BE, 64);
  err_t why;
  size_t first = commit_until_refused(a, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_GE(first, 32);
  CHECK_LE(first, 64);
  for (int i = 0; i < 5; i++) {
    size_t again = commit_until_refused(a, &why);
    CHECK_LE(first, again + 1);
  }
  close(a);
}

TEST(alloc_reduce_narrows_in_place) {
  int a = mem_mint(BE, 256);
  err_t why;
  size_t before = commit_until_refused(a, &why);
  CHECK_OK(sa_alloc_reduce(a, 16));
  size_t after = commit_until_refused(a, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_LE(after, 16);
  CHECK_GT(before, after);
  close(a);
}

TEST(alloc_reduce_below_spent_refused) {
  int a = mem_mint(BE, 256);
  void *x = NULL;
  REQUIRE_OK(try_map(a, 2 * MIB, &x));
  char *p = x;
  for (size_t i = 0; i < 64; i++) {
    p[i * PAGE] = 1;
  }
  CHECK_ERR(sa_alloc_reduce(a, 32), ERROR_NO_MEMORY);
  CHECK_OK(sa_munmap(x, 2 * MIB));
  close(a);

  int parent = mem_mint(BE, 256);
  int child = mint_from(parent, BE, 128);
  REQUIRE_OK(try_map(child, MIB, &x));
  err_t why;
  CHECK_EQ(commit_pages(x, 100, &why), 100);
  CHECK_ERR(sa_alloc_reduce(parent, 64), ERROR_NO_MEMORY);
  CHECK_OK(sa_munmap(x, MIB));
  CHECK_OK(sa_alloc_reduce(parent, 64));
  close(child);
  close(parent);
}

TEST(alloc_reduce_child_leaves_the_parent) {
  int p = mem_mint(BE, 256);
  int c = mint_from(p, BE, 128);
  err_t why;
  size_t before = commit_until_refused(p, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_OK(sa_alloc_reduce(c, 64));
  CHECK_LE(commit_until_refused(c, &why), 64);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  size_t after = commit_until_refused(p, &why);
  CHECK_LE(before, after + 4);
  CHECK_LE(after, before + 4);
  CHECK_OK(try_mint(p, BE, 256));
  close(c);
  close(p);
}

TEST(alloc_reserved_tier) {
  int r = mem_mint(RESERVED, 256);
  void *x = NULL;
  REQUIRE_OK(try_map(r, MIB, &x));
  memset(x, 0x31, 64 * PAGE);
  CHECK_ERR(sa_alloc_reduce(r, 32), ERROR_NO_MEMORY);
  CHECK_OK(sa_alloc_reduce(r, 256));
  CHECK_ERR(try_mint(r, RESERVED, 512), ERROR_NO_MEMORY);
  CHECK_OK(try_mint(r, RESERVED, 64));
  CHECK_EQ(((char *)x)[64 * PAGE - 1], 0x31);
  CHECK_OK(sa_munmap(x, MIB));
  close(r);
}

// A best-effort child of a reserve draws on the reserve's run: what it uses
// the reserve cannot, and the reserve's minter paid for all of it already.
TEST(alloc_best_effort_child_of_a_reserve_draws_on_its_run) {
  int p = mem_mint(BE, 200);
  int r = mint_from(p, RESERVED, 128);
  int c = mint_from(r, BE, 100);
  err_t why;
  void *pv = NULL;
  REQUIRE_OK(try_map(p, MIB, &pv));
  size_t beside = commit_pages(pv, 256, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  REQUIRE_OK(sa_munmap(pv, MIB));
  void *cv = NULL;
  REQUIRE_OK(try_map(c, MIB, &cv));
  size_t child = commit_pages(cv, 256, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_GE(child, 80);
  CHECK_LE(child, 100);
  void *rv = NULL;
  REQUIRE_OK(try_map(r, MIB, &rv));
  size_t own = commit_pages(rv, 256, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_LE(own, 128 - child);
  REQUIRE_OK(sa_munmap(rv, MIB));
  REQUIRE_OK(try_map(p, MIB, &pv));
  size_t after = commit_pages(pv, 256, &why);
  CHECK_GE(after + 4, beside);
  REQUIRE_OK(sa_munmap(pv, MIB));
  REQUIRE_OK(sa_munmap(cv, MIB));
  close(c);
  close(r);
  close(p);
}

// The run's idle end goes back to the minter, which can reserve it again.
TEST(alloc_reserve_reduce_gives_back_its_idle_frames) {
  int p = mem_mint(BE, 400);
  int r = mint_from(p, RESERVED, 300);
  CHECK_ERR(try_mint(p, RESERVED, 200), ERROR_NO_MEMORY);
  void *x = NULL;
  REQUIRE_OK(try_map(r, MIB, &x));
  memset(x, 0x32, 16 * PAGE);
  CHECK_OK(sa_alloc_reduce(r, 64));
  CHECK_OK(try_mint(p, RESERVED, 200));
  err_t why;
  size_t more = commit_pages((char *)x + 16 * PAGE, 256 - 16, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_LE(more, 64 - 16);
  CHECK_EQ(((char *)x)[16 * PAGE - 1], 0x32);
  CHECK_OK(sa_munmap(x, MIB));
  close(r);
  close(p);
}

TEST(alloc_reserved_mint_is_charged_to_the_minter) {
  int p = mem_mint(BE, 100);
  CHECK_ERR(try_mint(p, RESERVED, 200), ERROR_NO_MEMORY);
  int r = mint_from(p, RESERVED, 60);
  err_t why;
  size_t beside = commit_until_refused(p, &why);
  CHECK_ERR(why, ERROR_INVALID_USER_MEMORY);
  CHECK_GE(beside, 30);
  CHECK_LE(beside, 40);
  // What r hands out comes from the run p already paid for.
  void *v = NULL;
  REQUIRE_OK(try_map(r, MIB, &v));
  CHECK_EQ(commit_pages(v, 50, &why), 50);
  size_t again = commit_until_refused(p, &why);
  CHECK_LE(beside, again + 4);
  CHECK_LE(again, beside + 4);
  CHECK_OK(sa_munmap(v, MIB));
  close(r);
  CHECK_GE(commit_until_refused(p, &why), 90);
  CHECK_OK(try_mint(p, RESERVED, 90));
  close(p);
}

TEST(alloc_non_allocator_ods_refused) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int shm = -1;
  REQUIRE_OK(sa_shm_create(PAGE, &shm));
  int self = -1;
  REQUIRE_OK(sa_process_self(&self));
  int kp = -1;
  REQUIRE_OK(sa_kpoll_create(&kp));
  int closed = mem_mint(BE, 16);
  close(closed);
  const int bad[] = {r, w, shm, self, kp, closed, -1, 4095, 1 << 30};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    void *p = NULL;
    int od = -1;
    pid_t pid = -1;
    CHECK_ERR(try_map(bad[i], PAGE, &p), ERROR_INVALID_OD);
    CHECK_ERR(sa_shm_create_from(bad[i], PAGE, &od), ERROR_INVALID_OD);
    CHECK_ERR(sa_alloc_reduce(bad[i], NONE), ERROR_INVALID_OD);
    CHECK_ERR(sa_alloc_mint(bad[i], BE, 1, &od), ERROR_INVALID_OD);
    CHECK_ERR(sa_channel_from(bad[i], &od, &od), ERROR_INVALID_OD);
    CHECK_ERR(sa_kpoll_create_from(bad[i], &od), ERROR_INVALID_OD);
    err_t e = sa_fork_from(bad[i], &pid);
    if (ERROR_SUCCESS == e && 0 == pid) {
      mem_raw_exit(0);
    }
    CHECK_MSG(ERROR_INVALID_OD == e, "fork_from(%d): %s (%d)", bad[i],
              error_name(e), e);
  }
  void *out = NULL;
  err_t raw = syscall_long(SYS_MMAP, 0, PAGE, MEM_RW, MEM_ANON, (u64)-1, 0,
                           (u64)&out, (u64)1 << 40, 0, 0);
  CHECK_ERR(raw, ERROR_INVALID_OD);
  close(kp);
  close(self);
  close(shm);
  close(r);
  close(w);
}

static int fork_from_and_touch(int alloc, char *lazy, size_t length) {
  pid_t pid = -1;
  int child = -1;
  err_t e = sa_fork_handle_from(alloc, &pid, &child);
  if (ERROR_SUCCESS != e) {
    test_check_fail(__FILE__, __LINE__, "fork_from: %s (%d)", error_name(e), e);
    return -1;
  }
  if (0 == pid) {
    for (size_t off = 0; off < length; off += PAGE) {
      lazy[off] = 1;
    }
    mem_raw_exit(0);
  }
  return test_wait(child, 20000);
}

TEST(alloc_fork_charges_the_named_allocator) {
  size_t lazy_length = 4 * MIB;
  char *lazy = mem_map(lazy_length);
  struct usage_process self;
  if (!mem_self_usage(&self)) {
    test_skip("no usage snapshot");
  }
  u64 have = self.private_frames;
  int roomy = mem_mint(BE, have + 2048);
  CHECK_EQ(fork_from_and_touch(roomy, lazy, lazy_length), 0);
  close(roomy);
  int tight = mem_mint(BE, have + 256);
  CHECK_EQ(fork_from_and_touch(tight, lazy, lazy_length), MEM_FAULTED);
  close(tight);
  CHECK(mem_all_zero(lazy, lazy_length));
}

struct holder {
  int alloc;
  volatile u32 *ready;
};

static int holder_child(void *arg) {
  struct holder *h = arg;
  void *v = NULL;
  if (ERROR_SUCCESS != try_map(h->alloc, 2 * MIB, &v)) {
    return 70;
  }
  memset(v, 1, 64 * PAGE);
  if (ERROR_SUCCESS != sa_mmap_from(h->alloc, NULL, 8 * PAGE, MEM_RW,
                                    MEM_SHARED_ANON, -1, 0, &v)) {
    return 71;
  }
  __atomic_store_n(h->ready, 1, __ATOMIC_RELEASE);
  for (;;) {
    msleep(1000);
  }
}

TEST(alloc_dead_process_returns_its_charges) {
  int a = mem_mint(BE, 128);
  struct holder h = {a, mem_map_flags(PAGE, MEM_SHARED_ANON)};
  uint64_t n = test_scale(10);
  for (uint64_t i = 0; i < n; i++) {
    *h.ready = 0;
    int child = test_spawn(holder_child, &h);
    uint64_t deadline = test_now_ns() + 5000000000ull;
    while (0 == __atomic_load_n(h.ready, __ATOMIC_ACQUIRE) &&
           test_now_ns() < deadline) {
      msleep(1);
    }
    void *v = NULL;
    CHECK_OK(sa_process_kill(child));
    CHECK_EQ(test_wait(child, 10000), 137);
    REQUIRE_OK(try_map(a, 2 * MIB, &v));
    for (size_t p = 0; p < 100; p++) {
      err_t e = commit_page((char *)v + p * PAGE);
      CHECK_MSG(ERROR_SUCCESS == e, "round %llu page %zu: %s (%d)",
                (unsigned long long)i, p, error_name(e), e);
      if (ERROR_SUCCESS != e) {
        break;
      }
    }
    CHECK_OK(sa_munmap(v, 2 * MIB));
    if (test_failures()) {
      break;
    }
  }
  close(a);
}

TEST(alloc_mapping_keeps_a_closed_allocator_alive) {
  int p = mem_mint(BE, 256);
  int c = mint_from(p, BE, 128);
  void *v = NULL;
  REQUIRE_OK(try_map(c, 2 * MIB, &v));
  char *x = v;
  x[0] = 1;
  close(c);
  for (size_t i = 1; i < 64; i++) {
    x[i * PAGE] = (char)i;
  }
  err_t why;
  CHECK_LE(commit_until_refused(p, &why), 256 - 64);
  CHECK_OK(sa_munmap(v, 2 * MIB));
  CHECK_GE(commit_until_refused(p, &why), 240);
  close(p);
}

static int64_t live_object_count(void) {
  struct usage_system u;
  if (ERROR_SUCCESS != sa_system_usage(test_system_info_od(), &u)) {
    return -1;
  }
  return (int64_t)u.live_objects;
}

// c is closed while g, minted from it, still holds it, and h is p's other
// child. Counts every object in the system, so not beside other suites, and
// over rounds so that other processes' objects are noise next to one leaked
// per round.
TEST_CASE(alloc_closed_tree_is_released, 0, TEST_NO_STRESS) {
  enum { ROUNDS = 32 };
  int64_t before = live_object_count();
  for (int i = 0; i < ROUNDS; i++) {
    int p = mem_mint(BE, 256);
    int c = mint_from(p, BE, 128);
    int g = mint_from(c, BE, 64);
    int h = mint_from(p, BE, 16);
    close(c);
    close(g);
    close(h);
    close(p);
  }
  int64_t grown = live_object_count() - before;
  CHECK_MSG(grown < ROUNDS / 2, "%lld objects outlived %d rounds",
            (long long)grown, ROUNDS);
}
