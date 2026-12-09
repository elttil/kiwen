// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "thread.h"

#define KERNEL_HALF 0xffffffff80000000ULL
#define NON_CANONICAL 0x0000800000000000ULL

TEST(wait_mismatch_or_zero_timeout) {
  u32 word = 5;
  u64 start = test_now_ns();
  CHECK_OK(futex_wait(&word, 4, NULL));
  CHECK_ERR(futex_wait(&word, 5, FUTEX_MS(0)), ERROR_TIMEOUT);
  CHECK_LT(test_now_ns() - start, 5000000000ull);
  CHECK_EQ(word, 5);
}

TEST_CASE(wait_timeout_is_honoured, 0, TEST_NO_STRESS) {
  u32 word = 0;
  u64 start = test_now_ns();
  CHECK_ERR(futex_wait(&word, 0, FUTEX_MS(50)), ERROR_TIMEOUT);
  u64 ms = (test_now_ns() - start) / 1000000;
  CHECK_GE(ms, 45);
  CHECK_LE(ms, 1000);
  test_metric("timeout_50ms_actual_us", (int64_t)((test_now_ns() - start) / 1000));
}

TEST(wait_writes_back_what_is_left) {
  u32 word = 0;
  struct timespec t = {.tv_nsec = 1000000};
  CHECK_ERR(futex_wait(&word, 0, &t), ERROR_TIMEOUT);
  CHECK_EQ(t.tv_sec, 0);
  CHECK_EQ(t.tv_nsec, 0);
  t = (struct timespec){.tv_sec = 10};
  CHECK_OK(futex_wait(&word, 1, &t));
  CHECK_GE(t.tv_sec, 5);
  CHECK_LE(t.tv_sec, 10);
  t = (struct timespec){.tv_sec = TIMEOUT_FOREVER_SEC};
  CHECK_OK(futex_wait(&word, 1, &t));
  CHECK_EQ(t.tv_sec, TIMEOUT_FOREVER_SEC);
  CHECK_EQ(t.tv_nsec, 0);
}

struct waiters {
  u32 word;
  u32 neighbour;
  u32 arrived;
  u32 returned;
  err_t results[8];
};

static struct waiters ws;

static int waiter_fn(void *arg) {
  u64 i = (u64)arg;
  __atomic_fetch_add(&ws.arrived, 1, __ATOMIC_ACQ_REL);
  ws.results[i] = futex_wait(&ws.word, 0, FUTEX_MS(30000));
  __atomic_fetch_add(&ws.returned, 1, __ATOMIC_ACQ_REL);
  return 0;
}

TEST(wake_counts_are_exact) {
  enum { N = 6 };
  static struct thread t[N];
  for (u64 i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], waiter_fn, (void *)i));
  }
  CHECK(await_u32(&ws.arrived, N, 5000));
  msleep(30);
  CHECK_EQ(futex_wake_n(&ws.word, 0), 0);
  CHECK_EQ(futex_wake_n(&ws.neighbour, (u64)-1), 0);
  u32 total = 0;
  for (u64 k = 1; total < N && k < 200; k = (k % 3) + 1) {
    u64 woken = 0;
    CHECK_OK(futex_wake(&ws.word, k, &woken));
    CHECK_LE(woken, k);
    total += (u32)woken;
    CHECK(await_u32(&ws.returned, total, 5000));
    if (0 == woken) {
      msleep(20);
    } else {
      msleep(10);
      CHECK_EQ(ws.returned, total);
    }
  }
  CHECK_EQ(total, N);
  CHECK_EQ(futex_wake_n(&ws.word, (u64)-1), 0);
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
    CHECK_OK(ws.results[i]);
  }
}

static int timed_waiter_fn(void *arg) {
  __atomic_fetch_add(&ws.arrived, 1, __ATOMIC_ACQ_REL);
  ws.results[0] = futex_wait(&ws.word, 0, FUTEX_MS(300));
  return 0;
}

TEST(bad_addresses_refused) {
  u32 words[2] = {0, 0};
  u8 *misaligned = (u8 *)words + 1;
  u64 hole = (u64)unmapped_page();
  CHECK_ERR(futex_wait((u32 *)misaligned, 0, FUTEX_MS(0)),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(futex_wake((u32 *)misaligned, 1, &(u64){0}), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(futex_wait(NULL, 0, FUTEX_MS(0)), ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(futex_wait((u32 *)hole, 0, FUTEX_MS(0)), ERROR_INVALID_USER_MEMORY);
  const u64 outside[] = {KERNEL_HALF, NON_CANONICAL, 0xfffffffffffffffcULL};
  for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); i++) {
    u64 woken = 0;
    CHECK_ERR(futex_wait((u32 *)outside[i], 0, FUTEX_MS(0)),
              ERROR_INVALID_USER_MEMORY);
    CHECK_ERR(futex_wake((u32 *)outside[i], 1, &woken), ERROR_INVALID_ARGUMENT);
  }
  u64 woken = 99;
  CHECK_OK(futex_wake((u32 *)hole, 1, &woken));
  CHECK_EQ(woken, 0);

  ws.word = 0;
  ws.arrived = 0;
  struct thread t;
  REQUIRE_OK(thread_create(&t, timed_waiter_fn, NULL));
  CHECK(await_u32(&ws.arrived, 1, 5000));
  msleep(30);
  CHECK_ERR(futex_wake(&ws.word, 1, (u64 *)KERNEL_HALF),
            ERROR_INVALID_USER_MEMORY);
  CHECK_ERR(futex_wake(&ws.word, 1, NULL), ERROR_INVALID_USER_MEMORY);
  CHECK_OK(thread_join(&t, NULL));
  CHECK_MSG(ERROR_TIMEOUT == ws.results[0],
            "a wake refused for its out-pointer woke the waiter: %s (%d)",
            error_name(ws.results[0]), ws.results[0]);
}

static struct futex_mutex mutex;
static u64 plain_counter;
static u64 mutex_rounds;

static int mutex_fn(void *arg) {
  for (u64 i = 0; i < mutex_rounds; i++) {
    futex_mutex_lock(&mutex);
    u64 v = plain_counter;
    if (0 == i % 64) {
      thread_yield();
    }
    plain_counter = v + 1;
    futex_mutex_unlock(&mutex);
  }
  return 0;
}

TEST(mutex_counter_is_exact) {
  enum { N = 4 };
  static struct thread t[N];
  mutex_rounds = test_scale(20000);
  u64 start = test_now_ns();
  for (int i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], mutex_fn, NULL));
  }
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(plain_counter, N * mutex_rounds);
  CHECK_EQ(mutex.word, 0);
  test_metric("mutex_4x20000_us", (int64_t)((test_now_ns() - start) / 1000));
}

static u32 turn;
static u64 pingpong_rounds;

static int pong_fn(void *arg) {
  for (u64 i = 0; i < pingpong_rounds; i++) {
    while (1 != __atomic_load_n(&turn, __ATOMIC_ACQUIRE)) {
      UNUSED(futex_wait(&turn, 0, NULL));
    }
    __atomic_store_n(&turn, 0, __ATOMIC_RELEASE);
    futex_wake_n(&turn, 1);
  }
  return 0;
}

TEST_CASE(pingpong, 30000, 0) {
  pingpong_rounds = test_scale(2000);
  struct thread t;
  REQUIRE_OK(thread_create(&t, pong_fn, NULL));
  u64 start = test_now_ns();
  for (u64 i = 0; i < pingpong_rounds; i++) {
    __atomic_store_n(&turn, 1, __ATOMIC_RELEASE);
    futex_wake_n(&turn, 1);
    while (0 != __atomic_load_n(&turn, __ATOMIC_ACQUIRE)) {
      UNUSED(futex_wait(&turn, 1, NULL));
    }
  }
  u64 ns = test_now_ns() - start;
  CHECK_OK(thread_join(&t, NULL));
  test_metric("roundtrip_ns", (int64_t)(ns / pingpong_rounds));
}

struct lazy {
  u32 *word;
  u32 parked;
  err_t result;
  u32 seen;
};

static int lazy_fn(void *arg) {
  struct lazy *l = arg;
  __atomic_store_n(&l->parked, 1, __ATOMIC_RELEASE);
  l->result = futex_wait(l->word, 0, FUTEX_MS(10000));
  l->seen = __atomic_load_n(l->word, __ATOMIC_ACQUIRE);
  return 0;
}

TEST(wait_on_an_untouched_page) {
  void *page;
  REQUIRE_OK(sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &page));
  static struct lazy l;
  l.word = (u32 *)((u8 *)page + 0x800);
  struct thread t;
  REQUIRE_OK(thread_create(&t, lazy_fn, &l));
  CHECK(await_u32(&l.parked, 1, 5000));
  msleep(30);
  __atomic_store_n(l.word, 1, __ATOMIC_RELEASE);
  futex_wake_n(l.word, 1);
  CHECK_OK(thread_join(&t, NULL));
  CHECK_OK(l.result);
  CHECK_EQ(l.seen, 1);
  UNUSED(sa_munmap(page, 0x1000));
}

static int unmapped_waiter_fn(void *arg) {
  struct lazy *l = arg;
  *l->word = 0;
  __atomic_store_n(&l->parked, 1, __ATOMIC_RELEASE);
  l->result = futex_wait(l->word, 0, FUTEX_MS(20000));
  return 0;
}

TEST(waiter_survives_its_page_being_unmapped) {
  void *page;
  REQUIRE_OK(sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &page));
  static struct lazy l;
  l.word = (u32 *)page;
  struct thread t;
  REQUIRE_OK(thread_create(&t, unmapped_waiter_fn, &l));
  CHECK(await_u32(&l.parked, 1, 5000));
  msleep(50);
  CHECK_OK(sa_munmap(page, 0x1000));
  u64 total = 0;
  for (int i = 0; i < 200; i++) {
    total += futex_wake_n(l.word, 1);
    if (ERROR_SUCCESS == waitod_nohang(t.od, NULL, NULL)) {
      break;
    }
    msleep(10);
  }
  CHECK_OK(thread_join(&t, NULL));
  if (ERROR_INVALID_USER_MEMORY == l.result) {
    test_note("the waiter had not parked before the unmap");
  } else {
    CHECK_OK(l.result);
    CHECK_EQ(total, 1);
  }
}

struct shared_futex {
  u32 word;
  u32 parked;
};

static int fork_waiter_child(void *arg) {
  struct shared_futex *s = arg;
  __atomic_store_n(&s->parked, 1, __ATOMIC_RELEASE);
  err_t e = futex_wait(&s->word, 0, FUTEX_MS(1500));
  return ERROR_TIMEOUT == e ? 0 : ERROR_SUCCESS == e ? 1 : 2;
}

TEST(waiters_are_private_to_their_process) {
  struct shared_futex *s;
  bool shared = ERROR_SUCCESS ==
                sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, 0, 0, (void **)&s);
  if (!shared) {
    test_skip("no shared anonymous mapping");
  }
  memset(s, 0, sizeof(*s));
  int child = test_spawn(fork_waiter_child, s);
  CHECK(await_u32(&s->parked, 1, 10000));
  u64 woken = 0;
  u8 code = 0xFF;
  err_t e;
  while (ERROR_WAITOD_WOULD_BLOCK == (e = waitod_nohang(child, &code, NULL))) {
    woken += futex_wake_n(&s->word, (u64)-1);
    msleep(5);
  }
  close(child);
  CHECK_OK(e);
  CHECK_EQ(woken, 0);
  CHECK_MSG(0 == code, "the child's wait ended with code %d (1 = woken)",
            code);
  UNUSED(sa_munmap(s, 0x1000));
}

#define SPREAD 256
static u32 spread[SPREAD * 16];

static int spread_waiter_fn(void *arg) {
  UNUSED(futex_wait(&spread[(u64)arg * 16], 0, NULL));
  return 0;
}

static int killed_waiters_child(void *arg) {
  int ready = (int)(u64)arg;
  static struct thread t[16];
  for (u64 i = 0; i < 16; i++) {
    if (ERROR_SUCCESS != thread_create(&t[i], spread_waiter_fn,
                                       (void *)(i * 13 % SPREAD))) {
      return 3;
    }
  }
  msleep(30);
  u64 v = 1;
  UNUSED(sa_ipc_send(ready, &v, sizeof(v), NULL, 0, NULL, 5000));
  UNUSED(futex_wait(&spread[0], 0, NULL));
  return 4;
}

TEST(killed_process_leaves_no_waiters) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  int child = test_spawn(killed_waiters_child, (void *)(u64)w);
  u64 v;
  CHECK_OK(sa_ipc_recv(r, &v, sizeof(v), NULL, NULL, 0, NULL, 10000));
  msleep(30);
  CHECK_OK(sa_process_kill(child));
  CHECK_EQ(reap_within(child, 10000), 137);
  for (int round = 0; round < 4; round++) {
    for (u64 i = 0; i < SPREAD; i++) {
      CHECK_EQ(futex_wake_n(&spread[i * 16], (u64)-1), 0);
      CHECK_ERR(futex_wait(&spread[i * 16], 0, FUTEX_MS(0)), ERROR_TIMEOUT);
    }
  }
  close(r);
  close(w);
}

struct race {
  u32 word;
  u32 stop;
  u64 successes;
  u64 timeouts;
  u64 other;
};

static struct race race;

static int race_waiter_fn(void *arg) {
  u64 i = 0;
  while (!__atomic_load_n(&race.stop, __ATOMIC_ACQUIRE)) {
    u64 ms = i++ % 2;
    err_t e = futex_wait(&race.word, 0, FUTEX_MS(ms));
    if (ERROR_SUCCESS == e) {
      __atomic_fetch_add(&race.successes, 1, __ATOMIC_RELAXED);
    } else if (ERROR_TIMEOUT == e) {
      __atomic_fetch_add(&race.timeouts, 1, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add(&race.other, 1, __ATOMIC_RELAXED);
    }
  }
  return 0;
}

TEST_CASE(wake_racing_timeouts_is_counted_exactly, 30000, 0) {
  enum { N = 4 };
  static struct thread t[N];
  for (int i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], race_waiter_fn, NULL));
  }
  u64 woken = 0;
  u64 rounds = test_scale(20000);
  for (u64 i = 0; i < rounds; i++) {
    woken += futex_wake_n(&race.word, 1 + i % 3);
    if (0 == i % 16) {
      thread_yield();
    }
  }
  __atomic_store_n(&race.stop, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(race.other, 0);
  CHECK_EQ(race.successes, woken);
  test_note("%llu woken, %llu timed out", (unsigned long long)woken,
            (unsigned long long)race.timeouts);
}
