// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mem.h"

enum { ROUNDS = 7, PIECES = 3000 };

static int cmp_u64(const void *a, const void *b) {
  u64 x = *(const u64 *)a, y = *(const u64 *)b;
  return x < y ? -1 : x > y;
}

static u64 median(u64 *v, size_t n) {
  qsort(v, n, sizeof(*v), cmp_u64);
  return v[n / 2];
}

// Blocks in waitod() rather than polling like test_wait(), whose 1ms sleep
// would be most of what a fork+exec takes.
static void reap(int child) {
  u8 code = 0;
  err_t e;
  do {
    e = waitod(child, &code, NULL);
  } while (ERROR_RESTART == e);
  CHECK_OK(e);
  CHECK_EQ(code, 0);
  close(child);
}

// The parent's side of fork alone; the child exits at once.
static u64 time_fork(void) {
  u64 v[ROUNDS];
  for (int r = 0; r < ROUNDS; r++) {
    int child = -1;
    u64 start = test_now_ns();
    pid_t pid = fork_handle(&child);
    u64 elapsed = test_now_ns() - start;
    REQUIRE(-1 != pid);
    if (0 == pid) {
      mem_raw_exit(0);
    }
    reap(child);
    v[r] = elapsed;
  }
  return median(v, ROUNDS);
}

static u64 time_fork_exit(void) {
  u64 v[ROUNDS];
  for (int r = 0; r < ROUNDS; r++) {
    int child = -1;
    u64 start = test_now_ns();
    pid_t pid = fork_handle(&child);
    REQUIRE(-1 != pid);
    if (0 == pid) {
      mem_raw_exit(0);
    }
    reap(child);
    v[r] = test_now_ns() - start;
  }
  return median(v, ROUNDS);
}

static u64 time_fork_exec(void) {
  u64 v[ROUNDS];
  char *argv[] = {"/bin/true", NULL};
  for (int r = 0; r < ROUNDS; r++) {
    int child = -1;
    u64 start = test_now_ns();
    pid_t pid = fork_handle(&child);
    REQUIRE(-1 != pid);
    if (0 == pid) {
      execv(argv[0], argv);
      mem_raw_exit(99);
    }
    reap(child);
    v[r] = test_now_ns() - start;
  }
  return median(v, ROUNDS);
}

static void touch(char *p, size_t length, char value) {
  for (size_t off = 0; off < length; off += PAGE) {
    p[off] = value;
  }
}

static u64 time_touch(char *p, size_t pages, char value) {
  u64 start = test_now_ns();
  touch(p, pages * PAGE, value);
  return (test_now_ns() - start) / pages;
}

static void unmap_pieces(char **pieces) {
  for (int i = 0; i < PIECES; i++) {
    CHECK_OK(sa_munmap(pieces[i], PAGE));
  }
}

TEST_CASE(perf_fork, 120000, TEST_NO_STRESS | TEST_SERIAL) {
  test_metric("fork_bare_ns", (int64_t)time_fork());
  test_metric("fork_exec_true_bare_ns", (int64_t)time_fork_exec());

  char **pieces = malloc(PIECES * sizeof(char *));
  REQUIRE(pieces);
  for (int i = 0; i < PIECES; i++) {
    pieces[i] = mem_map(PAGE);
  }
  test_metric("fork_3000_maps_untouched_ns", (int64_t)time_fork());
  for (int i = 0; i < PIECES; i++) {
    pieces[i][0] = 1;
  }
  test_metric("fork_3000_maps_touched_ns", (int64_t)time_fork());
  unmap_pieces(pieces);

  char *one = mem_map(PIECES * PAGE);
  touch(one, PIECES * PAGE, 1);
  test_metric("fork_1_map_3000_pages_ns", (int64_t)time_fork());
  CHECK_OK(sa_munmap(one, PIECES * PAGE));

  for (int i = 0; i < PIECES; i++) {
    pieces[i] = malloc(4000);
    REQUIRE(pieces[i]);
    memset(pieces[i], 1, 4000);
  }
  test_metric("fork_3000_mallocs_ns", (int64_t)time_fork());
  test_metric("fork_exit_3000_mallocs_ns", (int64_t)time_fork_exit());
  test_metric("fork_exec_true_3000_mallocs_ns", (int64_t)time_fork_exec());
  for (int i = 0; i < PIECES; i++) {
    free(pieces[i]);
  }
  free(pieces);
}

struct after_fork {
  u64 child_write_ns;
  u64 child_rewrite_ns;
  u32 go;
};

TEST_CASE(perf_writes_after_fork, 120000, TEST_NO_STRESS | TEST_SERIAL) {
  struct after_fork *shared = mem_map_flags(PAGE, MEM_SHARED_ANON);
  char *p = mem_map(PIECES * PAGE);
  touch(p, PIECES * PAGE, 1);
  test_metric("write_backed_page_ns", (int64_t)time_touch(p, PIECES, 2));

  struct usage_system before, during;
  REQUIRE(mem_system_usage(&before));
  int child = -1;
  pid_t pid = fork_handle(&child);
  REQUIRE(-1 != pid);
  if (0 == pid) {
    while (0 == __atomic_load_n(&shared->go, __ATOMIC_ACQUIRE)) {
      msleep(1);
    }
    shared->child_write_ns = time_touch(p, PIECES, 3);
    shared->child_rewrite_ns = time_touch(p, PIECES, 4);
    mem_raw_exit(0);
  }
  REQUIRE(mem_system_usage(&during));
  test_metric("fork_frames_taken",
              (int64_t)before.free_frames - (int64_t)during.free_frames);
  test_metric("parent_write_after_fork_ns",
              (int64_t)time_touch(p, PIECES, 5));
  test_metric("parent_rewrite_after_fork_ns",
              (int64_t)time_touch(p, PIECES, 6));
  __atomic_store_n(&shared->go, 1, __ATOMIC_RELEASE);
  reap(child);
  test_metric("child_write_after_fork_ns", (int64_t)shared->child_write_ns);
  test_metric("child_rewrite_after_fork_ns",
              (int64_t)shared->child_rewrite_ns);
  for (size_t off = 0; off < PIECES * PAGE; off += PAGE) {
    if (6 != p[off]) {
      CHECK_EQ(p[off], 6);
      break;
    }
  }
  CHECK_OK(sa_munmap(p, PIECES * PAGE));
  CHECK_OK(sa_munmap(shared, PAGE));
}

enum { COW_PAGES = 64 };
#define COW_LENGTH (COW_PAGES * PAGE)

static bool wait_for(volatile u32 *flag, u32 value) {
  u64 deadline = test_now_ns() + 10000000000ull;
  while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) < value) {
    if (test_now_ns() > deadline) {
      return false;
    }
    msleep(1);
  }
  return true;
}

static void bump(volatile u32 *flag) {
  __atomic_fetch_add(flag, 1, __ATOMIC_RELEASE);
}

struct order {
  char *p;
  bool child_first;
  u32 step;
};

// Each side writes its own pattern in turn, and neither may see the other's.
static int order_child(void *arg) {
  struct order *o = arg;
  if (!o->child_first && !wait_for(&o->step, 1)) {
    return 70;
  }
  if (-1 != mem_verify(o->p, COW_LENGTH, 1)) {
    return 1;
  }
  mem_fill(o->p, COW_LENGTH, 3);
  bump(&o->step);
  if (!wait_for(&o->step, 2)) {
    return 71;
  }
  return -1 == mem_verify(o->p, COW_LENGTH, 3) ? 0 : 2;
}

static void run_order(bool child_first) {
  char *p = mem_map(COW_LENGTH);
  mem_fill(p, COW_LENGTH, 1);
  struct order *o = mem_map_flags(PAGE, MEM_SHARED_ANON);
  o->p = p;
  o->child_first = child_first;
  int child = test_spawn(order_child, o);
  if (child_first) {
    REQUIRE(wait_for(&o->step, 1));
  }
  CHECK_EQ(mem_verify(p, COW_LENGTH, 1), -1);
  mem_fill(p, COW_LENGTH, 2);
  bump(&o->step);
  CHECK_EQ(test_wait(child, 20000), 0);
  CHECK_EQ(mem_verify(p, COW_LENGTH, 2), -1);
  CHECK_OK(sa_munmap(o, PAGE));
  CHECK_OK(sa_munmap(p, COW_LENGTH));
}

TEST(fork_cow_parent_writes_first) {
  run_order(false);
}

TEST(fork_cow_child_writes_first) {
  run_order(true);
}

struct trio {
  char *p;
  u32 order[3];
  u32 turn;
};

// Waits its turn, writes its own pattern over every page, and checks it
// still sees only that once all three have written.
static int trio_member(struct trio *t, u32 me) {
  u32 position = 0;
  while (t->order[position] != me) {
    position++;
  }
  if (!wait_for(&t->turn, position)) {
    return 70;
  }
  bool before = -1 == mem_verify(t->p, COW_LENGTH, 1);
  mem_fill(t->p, COW_LENGTH, 10 + me);
  bump(&t->turn);
  if (!wait_for(&t->turn, 3)) {
    return 71;
  }
  return before && -1 == mem_verify(t->p, COW_LENGTH, 10 + me) ? 0 : 1;
}

static int trio_grandchild(void *arg) {
  return trio_member(arg, 2);
}

static int trio_child(void *arg) {
  int grandchild = test_spawn(trio_grandchild, arg);
  int mine = trio_member(arg, 1);
  int theirs = test_wait(grandchild, 20000);
  return 0 != mine ? mine : 0 != theirs ? 10 + theirs : 0;
}

TEST(fork_cow_three_holders_in_every_order) {
  static const u32 orders[6][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2},
                                   {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
  for (int k = 0; k < 6; k++) {
    char *p = mem_map(COW_LENGTH);
    mem_fill(p, COW_LENGTH, 1);
    struct trio *t = mem_map_flags(PAGE, MEM_SHARED_ANON);
    t->p = p;
    memcpy(t->order, orders[k], sizeof(t->order));
    int child = test_spawn(trio_child, t);
    CHECK_EQ(trio_member(t, 0), 0);
    CHECK_EQ(test_wait(child, 20000), 0);
    CHECK_OK(sa_munmap(t, PAGE));
    CHECK_OK(sa_munmap(p, COW_LENGTH));
  }
}

// The kernel writes through copyout(), which must copy a shared page
// rather than refuse it or write through it.
static int kernel_write(void *arg) {
  u64 *p = arg;
  u64 before[2] = {p[0], p[1]};
  if (ERROR_SUCCESS != syscall(SYS_UPTIME, (u64)p, 0, 0, 0, 0)) {
    return 1;
  }
  u64 now[2] = {p[0], p[1]};
  if (now[0] == before[0] && now[1] == before[1]) {
    return 2;
  }
  p[0] = before[0];
  p[1] = before[1];
  bool rest = -1 == mem_verify(p, COW_LENGTH, 1);
  p[0] = now[0];
  p[1] = now[1];
  return rest ? 0 : 3;
}

struct held {
  char *p;
  u32 go;
};

static int held_child(void *arg) {
  struct held *h = arg;
  if (!wait_for(&h->go, 1)) {
    return 70;
  }
  return -1 == mem_verify(h->p, COW_LENGTH, 1) ? 0 : 1;
}

TEST(fork_cow_kernel_write_copies_the_page) {
  char *p = mem_map(COW_LENGTH);
  mem_fill(p, COW_LENGTH, 1);
  CHECK_EQ(test_wait(test_spawn(kernel_write, p), 20000), 0);
  CHECK_EQ(mem_verify(p, COW_LENGTH, 1), -1);

  struct held *h = mem_map_flags(PAGE, MEM_SHARED_ANON);
  h->p = p;
  int child = test_spawn(held_child, h);
  CHECK_EQ(kernel_write(p), 0);
  bump(&h->go);
  CHECK_EQ(test_wait(child, 20000), 0);
  CHECK_OK(sa_munmap(h, PAGE));
  CHECK_OK(sa_munmap(p, COW_LENGTH));
}

static int mprotect_child(void *arg) {
  struct held *h = arg;
  if (ERROR_SUCCESS != sa_mprotect(h->p, COW_LENGTH, MEM_RW)) {
    return 1;
  }
  mem_fill(h->p, COW_LENGTH, 3);
  bump(&h->go);
  if (!wait_for(&h->go, 2)) {
    return 70;
  }
  return -1 == mem_verify(h->p, COW_LENGTH, 3) ? 0 : 2;
}

TEST(fork_cow_mprotect_writable_while_shared) {
  char *p = mem_map(COW_LENGTH);
  mem_fill(p, COW_LENGTH, 1);
  REQUIRE_OK(sa_mprotect(p, COW_LENGTH, PROT_READ));
  struct held *h = mem_map_flags(PAGE, MEM_SHARED_ANON);
  h->p = p;
  int child = test_spawn(mprotect_child, h);
  REQUIRE(wait_for(&h->go, 1));
  CHECK_EQ(mem_verify(p, COW_LENGTH, 1), -1);
  CHECK_OK(sa_mprotect(p, COW_LENGTH, MEM_RW));
  mem_fill(p, COW_LENGTH, 2);
  bump(&h->go);
  CHECK_EQ(test_wait(child, 20000), 0);
  CHECK_EQ(mem_verify(p, COW_LENGTH, 2), -1);
  CHECK_OK(sa_munmap(h, PAGE));
  CHECK_OK(sa_munmap(p, COW_LENGTH));
}

struct ticker {
  struct mem_thread thread;
  volatile u64 *count;
};

static void tick(void *arg) {
  struct ticker *k = arg;
  while (0 == __atomic_load_n(&k->thread.stop, __ATOMIC_ACQUIRE)) {
    (*k->count)++;
  }
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

static int frozen_child(void *arg) {
  volatile u64 *count = arg;
  u64 first = *count;
  u64 until = test_now_ns() + 2000000;
  while (test_now_ns() < until) {
    if (first != *count) {
      return 1;
    }
  }
  return 0;
}

// A thread still writing through a translation fork did not flush would
// show up in the child.
TEST(fork_cow_snapshot_holds_while_a_thread_writes) {
  struct ticker k;
  k.count = mem_map(PAGE);
  REQUIRE(mem_thread_start_fn(&k.thread, tick, &k));
  u64 deadline = test_now_ns() + 5000000000ull;
  while (*k.count < 1000 && test_now_ns() < deadline) {
    msleep(1);
  }
  REQUIRE(*k.count >= 1000);
  u64 rounds = test_scale(100);
  for (u64 i = 0; i < rounds; i++) {
    CHECK_EQ(test_wait(test_spawn(frozen_child, (void *)k.count), 20000), 0);
  }
  u64 before = *k.count;
  msleep(5);
  CHECK_GT(*k.count, before);
  __atomic_store_n(&k.thread.stop, 1, __ATOMIC_RELEASE);
  mem_thread_join(&k.thread);
  CHECK_OK(sa_munmap((void *)k.count, PAGE));
}

enum { HANDOFF_PAGES = 1024 };
#define HANDOFF_LENGTH (HANDOFF_PAGES * PAGE)

struct handoff {
  u64 limit;
  bool drop;
  u32 dropped;
};

// Forks B from an allocator of `limit` frames, optionally lets go of the
// region so B is its only holder, and returns how B's writes to it went.
static int handoff_a(void *arg) {
  struct handoff *h = arg;
  char *r = mem_map(HANDOFF_LENGTH);
  mem_fill(r, HANDOFF_LENGTH, 1);
  int x = mem_mint(ALLOC_TIER_BEST_EFFORT, (u64)4 << 30, h->limit);
  pid_t pid = -1;
  int child = -1;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_fork_handle_from(x, &pid, &child))) {
    test_note("fork_from: %s (%d)", error_name(e), e);
    return 60;
  }
  if (0 == pid) {
    if (!wait_for(&h->dropped, 1)) {
      mem_raw_exit(70);
    }
    if (-1 != mem_verify(r, HANDOFF_LENGTH, 1)) {
      mem_raw_exit(1);
    }
    mem_raw_exit((u64)mem_touch_here(r, HANDOFF_LENGTH));
  }
  if (h->drop) {
    CHECK_OK(sa_munmap(r, HANDOFF_LENGTH));
  }
  bump(&h->dropped);
  int code = test_wait(child, 20000);
  if (!h->drop && -1 != mem_verify(r, HANDOFF_LENGTH, 1)) {
    return 80;
  }
  return code;
}

static int handoff(u64 limit, bool drop) {
  struct handoff *h = mem_map_flags(PAGE, MEM_SHARED_ANON);
  h->limit = limit;
  h->drop = drop;
  int code = test_wait(test_spawn(handoff_a, h), 30000);
  CHECK_OK(sa_munmap(h, PAGE));
  return code;
}

TEST_CASE(fork_cow_writer_pays_for_what_it_writes, 0, TEST_SERIAL) {
  CHECK_EQ(handoff(HANDOFF_PAGES * 2, false), MEM_NO_FAULT);
  CHECK_EQ(handoff(HANDOFF_PAGES / 4, false), MEM_FAULTED);
  // Sole holder: no copy, but the frames' charge still moves to B.
  CHECK_EQ(handoff(HANDOFF_PAGES * 2, true), MEM_NO_FAULT);
  CHECK_EQ(handoff(HANDOFF_PAGES / 4, true), MEM_FAULTED);
}
