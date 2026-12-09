// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <string.h>
#include <sys/shm.h>
#include <unistd.h>

#include "mem.h"

// Each page of [p, p + pages * PAGE) is written in a child, and faults
// exactly where `read_only` says.
static void check_writes(char *p, size_t pages, const bool *read_only) {
  for (size_t i = 0; i < pages; i++) {
    int want = read_only[i] ? MEM_FAULTED : MEM_NO_FAULT;
    int got = mem_probe(p + i * PAGE, PAGE, true);
    CHECK_MSG(got == want, "page %zu: probe %d, want %d", i, got, want);
  }
}

static err_t randomfill(void *p, size_t length) {
  return syscall(SYS_RANDOMFILL, (u64)p, length, 0, 0, 0);
}

TEST(mprotect_toggles_writes) {
  char *p = mem_map(4 * PAGE);
  mem_fill(p, 2 * PAGE, 7);
  REQUIRE_OK(sa_mprotect(p, 4 * PAGE, PROT_READ));
  check_writes(p, 4, (bool[]){true, true, true, true});
  CHECK_EQ(mem_probe(p, 4 * PAGE, false), MEM_NO_FAULT);
  CHECK_EQ(mem_verify(p, 2 * PAGE, 7), -1);
  CHECK(mem_all_zero(p + 2 * PAGE, 2 * PAGE));
  REQUIRE_OK(sa_mprotect(p, 4 * PAGE, MEM_RW));
  mem_fill(p, 4 * PAGE, 9);
  CHECK_EQ(mem_verify(p, 4 * PAGE, 9), -1);
  CHECK_OK(sa_munmap(p, 4 * PAGE));
}

TEST(mprotect_middle_of_a_mapping_leaves_the_sides) {
  char *p = mem_map(8 * PAGE);
  mem_fill(p, 8 * PAGE, 3);
  REQUIRE_OK(sa_mprotect(p + 3 * PAGE, 2 * PAGE, PROT_READ));
  check_writes(p, 8,
               (bool[]){false, false, false, true, true, false, false, false});
  CHECK_EQ(mem_verify(p, 8 * PAGE, 3), -1);
  CHECK_OK(sa_munmap(p, 8 * PAGE));
  CHECK_EQ(mem_probe(p, 8 * PAGE, false), MEM_FAULTED);
}

TEST(mprotect_cuts_two_adjacent_mappings) {
  char *p = mem_free_range(4 * PAGE);
  REQUIRE_OK(mem_map_fixed(p, 2 * PAGE, MEM_ANON, NULL));
  REQUIRE_OK(mem_map_fixed(p + 2 * PAGE, 2 * PAGE, MEM_ANON, NULL));
  mem_fill(p, 4 * PAGE, 5);
  REQUIRE_OK(sa_mprotect(p + PAGE, 2 * PAGE, PROT_READ));
  check_writes(p, 4, (bool[]){false, true, true, false});
  CHECK_EQ(mem_verify(p, 4 * PAGE, 5), -1);
  CHECK_OK(sa_munmap(p, 4 * PAGE));
}

TEST(mprotect_refusals_change_nothing) {
  char *p = mem_map(3 * PAGE);
  REQUIRE_OK(sa_munmap(p + PAGE, PAGE));
  CHECK_ERR(sa_mprotect(p, 3 * PAGE, PROT_READ), ERROR_MMAP_INVALID_MAP);
  CHECK_ERR(sa_mprotect(p + PAGE, PAGE, PROT_READ), ERROR_MMAP_INVALID_MAP);
  CHECK_ERR(sa_mprotect(p + 1, PAGE, PROT_READ), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_mprotect(p, 0, PROT_READ), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_mprotect(p, PAGE, PROT_NONE), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(sa_mprotect(p, PAGE, PROT_READ | (1 << 3)), ERROR_INVALID_ARGUMENT);
  check_writes(p, 3, (bool[]){false, true, false});
  CHECK_OK(sa_munmap(p, 3 * PAGE));
}

TEST(mprotect_read_only_refuses_syscall_writes) {
  char *p = mem_map(2 * PAGE);
  memset(p, 0, PAGE);
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  u8 msg[64];
  memset(msg, 0x5a, sizeof(msg));
  CHECK_OK(sa_ipc_send(w, msg, sizeof(msg), NULL, 0, NULL, 0));
  REQUIRE_OK(sa_mprotect(p, 2 * PAGE, PROT_READ));
  CHECK_ERR(sa_ipc_recv(r, p, PAGE, NULL, NULL, 0, NULL, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(sa_ipc_recv(r, p + PAGE, PAGE, NULL, NULL, 0, NULL, 0),
            ERROR_INVALID_USER_MEMORY);
  REQUIRE_OK(sa_mprotect(p, 2 * PAGE, MEM_RW));
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(r, p + PAGE, PAGE, &len, NULL, 0, NULL, 0));
  CHECK_EQ(len, sizeof(msg));
  CHECK_MEM_EQ(p + PAGE, msg, sizeof(msg));
  close(r);
  close(w);
  CHECK_OK(sa_munmap(p, 2 * PAGE));
}

TEST(mprotect_one_shared_view_leaves_the_other) {
  int od = -1;
  REQUIRE_OK(sa_shm_create(PAGE, &od));
  void *a = NULL, *b = NULL;
  REQUIRE_OK(sa_mmap(NULL, PAGE, MEM_RW, MAP_SHARED, od, 0, &a));
  REQUIRE_OK(sa_mmap(NULL, PAGE, MEM_RW, MAP_SHARED, od, 0, &b));
  REQUIRE_OK(sa_mprotect(a, PAGE, PROT_READ));
  CHECK_EQ(mem_probe(a, PAGE, true), MEM_FAULTED);
  CHECK_EQ(mem_probe(b, PAGE, true), MEM_NO_FAULT);
  ((volatile char *)b)[9] = 17;
  CHECK_EQ(((volatile char *)a)[9], 17);
  close(od);
  CHECK_OK(sa_munmap(a, PAGE));
  CHECK_OK(sa_munmap(b, PAGE));
}

struct writer {
  volatile char *page;
  u32 writes;
};

struct drop_report {
  u32 dropped;
  u32 at_drop;
  u32 latest;
};

static void keep_writing(void *arg) {
  struct writer *w = arg;
  for (;;) {
    w->page[0]++;
    __atomic_fetch_add(&w->writes, 1, __ATOMIC_RELEASE);
  }
}

static int drop_under_a_writer(void *arg) {
  struct drop_report *report = arg;
  static struct writer w;
  w.page = mem_map(PAGE);
  struct mem_thread t;
  if (!mem_thread_start_fn(&t, keep_writing, &w)) {
    return 1;
  }
  u64 deadline = test_now_ns() + 5000000000ull;
  while (__atomic_load_n(&w.writes, __ATOMIC_ACQUIRE) < 1000) {
    if (test_now_ns() > deadline) {
      return 2;
    }
  }
  if (ERROR_SUCCESS != sa_mprotect((void *)w.page, PAGE, PROT_READ)) {
    return 3;
  }
  report->at_drop = __atomic_load_n(&w.writes, __ATOMIC_ACQUIRE);
  __atomic_store_n(&report->dropped, 1, __ATOMIC_RELEASE);
  deadline = test_now_ns() + 2000000000ull;
  while (test_now_ns() < deadline) {
    report->latest = __atomic_load_n(&w.writes, __ATOMIC_ACQUIRE);
  }
  return 4;
}

// Once mprotect returns, the sibling has at most the one write it was making
// left before it faults; a missing shootdown lets it run to the next tick.
TEST_CASE(mprotect_drop_reaches_a_sibling_on_another_core, 20000, 0) {
  struct drop_report *report = mem_map_flags(PAGE, MEM_SHARED_ANON);
  memset(report, 0, sizeof(*report));
  CHECK_EQ(test_wait(test_spawn(drop_under_a_writer, report), 10000),
           128 + SIGSEGV);
  REQUIRE(report->dropped);
  if (report->latest > report->at_drop) {
    CHECK_LE(report->latest - report->at_drop, 1);
  }
  CHECK_OK(sa_munmap(report, PAGE));
}

#define RACE_PAGES 32

struct toucher {
  char *base;
  u32 round;
  u32 touched;
  u32 done;
  u32 stop;
};

static void touch_each_round(void *arg) {
  struct toucher *t = arg;
  for (u32 seen = 0;;) {
    u32 round;
    while (seen == (round = __atomic_load_n(&t->round, __ATOMIC_ACQUIRE))) {
      if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) {
        syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
      }
    }
    for (size_t i = 0; i < RACE_PAGES; i++) {
      UNUSED(randomfill(t->base + i * PAGE, 8));
      __atomic_store_n(&t->touched, (u32)i + 1, __ATOMIC_RELEASE);
    }
    seen = round;
    __atomic_store_n(&t->done, round, __ATOMIC_RELEASE);
  }
}

// Drops to read-only while a sibling first-touches the pages through the
// kernel; no page may come out writable.
TEST_CASE(mprotect_races_first_touch, 60000, 0) {
  static struct toucher t;
  memset(&t, 0, sizeof(t));
  t.base = mem_free_range(RACE_PAGES * PAGE);
  struct mem_thread thread;
  REQUIRE(mem_thread_start_fn(&thread, touch_each_round, &t));
  u64 rounds = test_scale(300);
  u64 writable = 0;
  for (u32 round = 1; round <= rounds; round++) {
    REQUIRE_OK(mem_map_fixed(t.base, RACE_PAGES * PAGE, MEM_ANON, NULL));
    __atomic_store_n(&t.touched, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t.round, round, __ATOMIC_RELEASE);
    // Dropped part way through the sibling's first touches, not before them.
    u32 after = round % (RACE_PAGES / 2);
    u64 deadline = test_now_ns() + 5000000000ull;
    while (__atomic_load_n(&t.touched, __ATOMIC_ACQUIRE) < after &&
           round != __atomic_load_n(&t.done, __ATOMIC_ACQUIRE)) {
      REQUIRE(test_now_ns() < deadline);
    }
    REQUIRE_OK(sa_mprotect(t.base, RACE_PAGES * PAGE, PROT_READ));
    while (round != __atomic_load_n(&t.done, __ATOMIC_ACQUIRE)) {
      REQUIRE(test_now_ns() < deadline);
    }
    for (size_t i = 0; i < RACE_PAGES; i++) {
      writable += (ERROR_SUCCESS == randomfill(t.base + i * PAGE, 8));
    }
    REQUIRE_OK(sa_munmap(t.base, RACE_PAGES * PAGE));
  }
  __atomic_store_n(&t.stop, 1, __ATOMIC_RELEASE);
  mem_thread_join(&thread);
  CHECK_EQ(writable, 0);
}
