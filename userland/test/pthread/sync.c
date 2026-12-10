// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <unistd.h>

#include "harness.h"

#define THREADS 4

static void start_n(int n, void *(*fn)(void *), void **args, pthread_t *out) {
  for (int i = 0; i < n; i++) {
    REQUIRE_EQ(pthread_create(&out[i], NULL, fn, args ? args[i] : NULL), 0);
  }
}

static void join_n(int n, pthread_t *t) {
  for (int i = 0; i < n; i++) {
    CHECK_EQ(pthread_join(t[i], NULL), 0);
  }
}

static pthread_mutex_t counter_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile u64 counter;
static u64 counter_rounds;

static void *count_under_lock(void *arg) {
  (void)arg;
  for (u64 i = 0; i < counter_rounds; i++) {
    pthread_mutex_lock(&counter_lock);
    u64 v = counter;
    if (0 == i % 1024) {
      usleep(10);
    }
    counter = v + 1;
    pthread_mutex_unlock(&counter_lock);
  }
  return NULL;
}

TEST(mutex_static_contention) {
  counter = 0;
  counter_rounds = test_scale(20000);
  pthread_t t[THREADS];
  start_n(THREADS, count_under_lock, NULL, t);
  join_n(THREADS, t);
  CHECK_EQ(counter, THREADS * counter_rounds);
}

TEST(mutex_init_default) {
  pthread_mutex_t m;
  CHECK_EQ(pthread_mutex_init(&m, NULL), 0);
  CHECK_EQ(pthread_mutex_trylock(&m), 0);
  CHECK_EQ(pthread_mutex_trylock(&m), EBUSY);
  CHECK_EQ(pthread_mutex_unlock(&m), 0);
  CHECK_EQ(pthread_mutex_destroy(&m), 0);
}

static pthread_mutex_t shared_recursive;

static void *trylock_result(void *arg) {
  (void)arg;
  int rc = pthread_mutex_trylock(&shared_recursive);
  if (0 == rc) {
    pthread_mutex_unlock(&shared_recursive);
  }
  return (void *)(uptr)rc;
}

static int trylock_from_other_thread(void) {
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, trylock_result, NULL), 0);
  void *rv;
  CHECK_EQ(pthread_join(t, &rv), 0);
  return (int)(uptr)rv;
}

TEST(mutex_init_recursive_attr) {
  pthread_mutexattr_t attr;
  CHECK_EQ(pthread_mutexattr_init(&attr), 0);
  int type = -1;
  CHECK_EQ(pthread_mutexattr_gettype(&attr, &type), 0);
  CHECK_EQ(type, PTHREAD_MUTEX_DEFAULT);
  CHECK_EQ(pthread_mutexattr_settype(&attr, 77), EINVAL);
  CHECK_EQ(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE), 0);
  CHECK_EQ(pthread_mutexattr_gettype(&attr, &type), 0);
  CHECK_EQ(type, PTHREAD_MUTEX_RECURSIVE);
  CHECK_EQ(pthread_mutex_init(&shared_recursive, &attr), 0);
  CHECK_EQ(pthread_mutexattr_destroy(&attr), 0);

  CHECK_EQ(pthread_mutex_lock(&shared_recursive), 0);
  CHECK_EQ(pthread_mutex_lock(&shared_recursive), 0);
  CHECK_EQ(pthread_mutex_trylock(&shared_recursive), 0);
  CHECK_EQ(trylock_from_other_thread(), EBUSY);
  CHECK_EQ(pthread_mutex_unlock(&shared_recursive), 0);
  CHECK_EQ(pthread_mutex_unlock(&shared_recursive), 0);
  CHECK_EQ(trylock_from_other_thread(), EBUSY);
  CHECK_EQ(pthread_mutex_unlock(&shared_recursive), 0);
  CHECK_EQ(trylock_from_other_thread(), 0);
  CHECK_EQ(pthread_mutex_destroy(&shared_recursive), 0);
}

// A lost wakeup costs a 5 s re-poll in pthread_cond_timedwait(), so the
// time a handoff takes is part of what these check.
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queue_nonempty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t queue_nonfull = PTHREAD_COND_INITIALIZER;
static int queue_items;
static u64 queue_rounds;
static u64 consumed;

static void *consume(void *arg) {
  (void)arg;
  for (u64 i = 0; i < queue_rounds; i++) {
    pthread_mutex_lock(&queue_lock);
    while (0 == queue_items) {
      pthread_cond_wait(&queue_nonempty, &queue_lock);
    }
    queue_items--;
    consumed++;
    pthread_cond_signal(&queue_nonfull);
    pthread_mutex_unlock(&queue_lock);
  }
  return NULL;
}

TEST(cond_wait_signal_handoff) {
  queue_items = 0;
  consumed = 0;
  queue_rounds = test_scale(2000);
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, consume, NULL), 0);
  u64 start = test_now_ns();
  for (u64 i = 0; i < queue_rounds; i++) {
    pthread_mutex_lock(&queue_lock);
    while (1 == queue_items) {
      pthread_cond_wait(&queue_nonfull, &queue_lock);
    }
    queue_items++;
    pthread_cond_signal(&queue_nonempty);
    pthread_mutex_unlock(&queue_lock);
  }
  CHECK_EQ(pthread_join(t, NULL), 0);
  u64 ms = (test_now_ns() - start) / 1000000;
  test_metric("handoff_ms", (int64_t)ms);
  CHECK_EQ(consumed, queue_rounds);
  if (!test_stressing()) {
    CHECK_MSG(ms < 4000, "%llu round trips took %llu ms",
              (unsigned long long)queue_rounds, (unsigned long long)ms);
  }
}

static pthread_mutex_t gate_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate;
static int gate_open;
static volatile int gate_waiting;
static volatile int gate_passed;

static void *wait_at_gate(void *arg) {
  (void)arg;
  pthread_mutex_lock(&gate_lock);
  gate_waiting++;
  while (!gate_open) {
    pthread_cond_wait(&gate, &gate_lock);
  }
  gate_passed++;
  pthread_mutex_unlock(&gate_lock);
  return NULL;
}

TEST(cond_init_broadcast_wakes_all) {
  CHECK_EQ(pthread_cond_init(&gate, NULL), 0);
  gate_open = 0;
  gate_waiting = 0;
  gate_passed = 0;
  pthread_t t[THREADS];
  start_n(THREADS, wait_at_gate, NULL, t);
  while (THREADS != gate_waiting) {
    usleep(1000);
  }
  usleep(20000);
  u64 start = test_now_ns();
  pthread_mutex_lock(&gate_lock);
  gate_open = 1;
  pthread_cond_broadcast(&gate);
  pthread_mutex_unlock(&gate_lock);
  join_n(THREADS, t);
  u64 ms = (test_now_ns() - start) / 1000000;
  CHECK_EQ(gate_passed, THREADS);
  CHECK_MSG(ms < 1000, "broadcast took %llu ms to release everyone",
            (unsigned long long)ms);
  CHECK_EQ(pthread_cond_destroy(&gate), 0);
}

static pthread_key_t key;

static void *key_in_thread(void *arg) {
  void *before = pthread_getspecific(key);
  pthread_setspecific(key, arg);
  void *mine = pthread_getspecific(key);
  pthread_setspecific(key, (void *)((uptr)arg + 1));
  void *changed = pthread_getspecific(key);
  return (void *)(uptr)(NULL == before && arg == mine &&
                        (void *)((uptr)arg + 1) == changed);
}

TEST(keys_are_per_thread) {
  REQUIRE_EQ(pthread_key_create(&key, NULL), 0);
  CHECK(NULL == pthread_getspecific(key));
  CHECK_EQ(pthread_setspecific(key, (void *)0x100), 0);
  pthread_t t[THREADS];
  void *args[THREADS];
  for (int i = 0; i < THREADS; i++) {
    args[i] = (void *)(uptr)(0x1000 * (i + 1));
  }
  start_n(THREADS, key_in_thread, args, t);
  for (int i = 0; i < THREADS; i++) {
    void *ok = NULL;
    CHECK_EQ(pthread_join(t[i], &ok), 0);
    CHECK_MSG(ok, "thread %d saw the wrong values for its key", i);
  }
  CHECK_EQ((u64)pthread_getspecific(key), 0x100);
  CHECK_EQ(pthread_key_delete(key), 0);
}

static pthread_once_t once = PTHREAD_ONCE_INIT;
static volatile int once_runs;
static volatile int once_go;

static void once_init(void) {
  usleep(20000);
  __atomic_fetch_add(&once_runs, 1, __ATOMIC_RELAXED);
}

static void *call_once(void *arg) {
  (void)arg;
  while (!once_go) {
    usleep(100);
  }
  pthread_once(&once, once_init);
  return (void *)(uptr)once_runs;
}

TEST(once_runs_once) {
  pthread_t t[THREADS];
  start_n(THREADS, call_once, NULL, t);
  once_go = 1;
  for (int i = 0; i < THREADS; i++) {
    void *seen = NULL;
    CHECK_EQ(pthread_join(t[i], &seen), 0);
    CHECK_EQ((u64)seen, 1);
  }
  CHECK_EQ(once_runs, 1);
}

// On one core a handoff without a working yield waits for a 10 ms tick, so
// 600 of them take about 6 s; with one they take a switch each.
static volatile int turn;
static u64 yield_rounds;

static void *yield_pong(void *arg) {
  (void)arg;
  for (u64 i = 0; i < yield_rounds; i++) {
    while (1 != turn) {
      sched_yield();
    }
    turn = 0;
  }
  return NULL;
}

TEST(sched_yield_hands_over) {
  turn = 0;
  yield_rounds = 300;
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, yield_pong, NULL), 0);
  u64 start = test_now_ns();
  for (u64 i = 0; i < yield_rounds; i++) {
    turn = 1;
    while (0 != turn) {
      errno = 0;
      CHECK_EQ(sched_yield(), 0);
      CHECK_EQ(errno, 0);
    }
  }
  CHECK_EQ(pthread_join(t, NULL), 0);
  u64 ms = (test_now_ns() - start) / 1000000;
  test_metric("yield_pingpong_ms", (int64_t)ms);
  CHECK_MSG(ms < 1500, "%llu yield round trips took %llu ms",
            (unsigned long long)yield_rounds, (unsigned long long)ms);
}
