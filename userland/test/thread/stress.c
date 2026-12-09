// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "thread.h"

static u32 bad;

static void note_bad(void) {
  __atomic_fetch_add(&bad, 1, __ATOMIC_RELAXED);
}

static int leaf_fn(void *arg) {
  return (int)(u64)arg;
}

static int middle_fn(void *arg) {
  struct thread t;
  if (ERROR_SUCCESS != thread_create(&t, leaf_fn, arg)) {
    note_bad();
    return 0;
  }
  u8 code = 0;
  pid_t tid = 0;
  if (ERROR_SUCCESS != waitod(t.od, &code, &tid) || (u64)tid != t.tid ||
      code != (u8)(u64)arg) {
    note_bad();
  }
  close(t.od);
  thread_free(&t);
  return (int)(u64)arg + 1;
}

static u64 rounds;

static int churn_worker_fn(void *arg) {
  u64 me = (u64)arg;
  for (u64 r = 0; r < rounds; r++) {
    struct thread t[4];
    for (u64 i = 0; i < 4; i++) {
      if (ERROR_SUCCESS != thread_create(&t[i], middle_fn,
                                         (void *)((me * 16 + i) & 0x7f))) {
        note_bad();
        t[i].od = -1;
      }
    }
    for (u64 i = 0; i < 4; i++) {
      if (t[i].od < 0) {
        continue;
      }
      u8 code = 0;
      if (ERROR_SUCCESS != waitod(t[i].od, &code, NULL) ||
          code != (u8)(((me * 16 + i) & 0x7f) + 1)) {
        note_bad();
      }
      close(t[i].od);
      thread_free(&t[i]);
    }
  }
  return 0;
}

STRESS_TEST(nested_create_join_on_all_cores) {
  enum { N = 6 };
  rounds = test_scale(40);
  struct thread t[N];
  for (u64 i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], churn_worker_fn, (void *)i));
  }
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(bad, 0);
}

static struct futex_mutex mutex;
static u64 guarded_a, guarded_b;

static int contend_fn(void *arg) {
  for (u64 i = 0; i < rounds; i++) {
    futex_mutex_lock(&mutex);
    if (guarded_a != guarded_b) {
      note_bad();
    }
    guarded_a++;
    if (0 == i % 16) {
      thread_yield();
    }
    guarded_b++;
    futex_mutex_unlock(&mutex);
  }
  return 0;
}

STRESS_TEST(mutex_contention_many_threads) {
  enum { N = 16 };
  rounds = test_scale(3000);
  static struct thread t[N];
  for (int i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], contend_fn, NULL));
  }
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(bad, 0);
  CHECK_EQ(guarded_a, N * rounds);
  CHECK_EQ(guarded_b, N * rounds);
}

struct pair {
  int ping_r, ping_w, pong_r, pong_w;
};

static int ping_fn(void *arg) {
  struct pair *p = arg;
  for (u64 i = 0; i < rounds * 20; i++) {
    u64 got = 0;
    if (ERROR_SUCCESS != sa_ipc_send(p->ping_w, &i, sizeof(i), NULL, 0, NULL,
                                     10000) ||
        ERROR_SUCCESS != sa_ipc_recv(p->pong_r, &got, sizeof(got), NULL, NULL,
                                     0, NULL, 10000) ||
        got != i + 1) {
      note_bad();
      return 1;
    }
  }
  return 0;
}

static int pong_fn(void *arg) {
  struct pair *p = arg;
  for (u64 i = 0; i < rounds * 20; i++) {
    u64 got = 0;
    if (ERROR_SUCCESS != sa_ipc_recv(p->ping_r, &got, sizeof(got), NULL, NULL,
                                     0, NULL, 10000) ||
        got != i) {
      note_bad();
      return 1;
    }
    got++;
    if (ERROR_SUCCESS != sa_ipc_send(p->pong_w, &got, sizeof(got), NULL, 0,
                                     NULL, 10000)) {
      note_bad();
      return 1;
    }
  }
  return 0;
}

static int remap_fn(void *arg) {
  u64 me = (u64)arg;
  for (u64 r = 0; r < rounds * 4; r++) {
    u64 pages = 1 + r % 16;
    u64 *p;
    if (ERROR_SUCCESS != sa_mmap(NULL, pages * 0x1000, PROT_READ | PROT_WRITE,
                                 MAP_ANONYMOUS | MAP_PRIVATE, 0, 0,
                                 (void **)&p)) {
      note_bad();
      continue;
    }
    for (u64 i = 0; i < pages * 512; i += 128) {
      if (0 != p[i]) {
        note_bad();
      }
      p[i] = (me << 40) | (r << 16) | i;
    }
    for (u64 i = 0; i < pages * 512; i += 128) {
      if (((me << 40) | (r << 16) | i) != p[i]) {
        note_bad();
      }
    }
    UNUSED(sa_munmap(p, pages * 0x1000));
  }
  return 0;
}

STRESS_TEST(ipc_and_mmap_in_one_address_space) {
  rounds = test_scale(50);
  static struct pair pairs[2];
  static struct thread t[8];
  int n = 0;
  for (int i = 0; i < 2; i++) {
    REQUIRE_OK(sa_channel(&pairs[i].ping_r, &pairs[i].ping_w));
    REQUIRE_OK(sa_channel(&pairs[i].pong_r, &pairs[i].pong_w));
    REQUIRE_OK(thread_create(&t[n++], ping_fn, &pairs[i]));
    REQUIRE_OK(thread_create(&t[n++], pong_fn, &pairs[i]));
  }
  for (u64 i = 0; i < 4; i++) {
    REQUIRE_OK(thread_create(&t[n++], remap_fn, (void *)(i + 1)));
  }
  for (int i = 0; i < n; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(bad, 0);
  for (int i = 0; i < 2; i++) {
    close(pairs[i].ping_r);
    close(pairs[i].ping_w);
    close(pairs[i].pong_r);
    close(pairs[i].pong_w);
  }
}

#define READERS 3
static volatile u64 *volatile remap_page;
static u32 generation;
static u32 acked[READERS];
static u32 remap_stop;

static int remap_reader_fn(void *arg) {
  u64 me = (u64)arg;
  u32 last = 0;
  while (!__atomic_load_n(&remap_stop, __ATOMIC_ACQUIRE)) {
    u32 g = __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
    if (g == last) {
      __builtin_ia32_pause();
      continue;
    }
    for (int i = 0; i < 64; i++) {
      if (g != remap_page[0]) {
        note_bad();
        break;
      }
    }
    last = g;
    __atomic_store_n(&acked[me], g, __ATOMIC_RELEASE);
  }
  return 0;
}

STRESS_TEST(remap_under_readers_never_reads_stale) {
  void *a;
  REQUIRE_OK(sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &a));
  remap_page = a;
  struct thread t[READERS];
  for (u64 i = 0; i < READERS; i++) {
    REQUIRE_OK(thread_create(&t[i], remap_reader_fn, (void *)i));
  }
  u64 gens = test_scale(100);
  for (u32 g = 1; g <= gens; g++) {
    UNUSED(sa_munmap(a, 0x1000));
    void *b = NULL;
    if (ERROR_SUCCESS != sa_mmap(a, 0x1000, PROT_READ | PROT_WRITE,
                                 MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, 0,
                                 0, &b) ||
        a != b) {
      CHECK_MSG(false, "remap %u did not land at %p", g, a);
      break;
    }
    remap_page[0] = g;
    __atomic_store_n(&generation, g, __ATOMIC_RELEASE);
    for (int i = 0; i < READERS; i++) {
      if (!await_u32(&acked[i], g, 10000)) {
        CHECK_MSG(false, "reader %d stuck before generation %u", i, g);
        g = (u32)gens;
        break;
      }
    }
  }
  __atomic_store_n(&remap_stop, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < READERS; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(bad, 0);
  UNUSED(sa_munmap(a, 0x1000));
}

#define TARGETS 4
static __thread u32 got;
static u32 got_by[TARGETS + 1];
static u32 storm_stop;

static void storm_handler(int sig) {
  got++;
}

static int storm_target_fn(void *arg) {
  u64 me = (u64)arg;
  u32 word = 0;
  u64 i = 0;
  while (!__atomic_load_n(&storm_stop, __ATOMIC_ACQUIRE)) {
    switch (i++ % 3) {
    case 0:
      UNUSED(futex_wait(&word, 0, FUTEX_MS(1)));
      break;
    case 1:
      msleep(1);
      break;
    default:
      for (int k = 0; k < 10000; k++) {
        __asm__ volatile("" ::: "memory");
      }
    }
  }
  got_by[me] = got;
  return 0;
}

STRESS_TEST(thread_signal_storm) {
  signal(SIGHUP, storm_handler);
  struct thread t[TARGETS];
  u32 sent[TARGETS] = {0};
  for (u64 i = 0; i < TARGETS; i++) {
    REQUIRE_OK(thread_create(&t[i], storm_target_fn, (void *)(i + 1)));
  }
  u64 state = test_seed();
  u64 n = test_scale(1000);
  for (u64 i = 0; i < n; i++) {
    u64 k = test_rand(&state) % TARGETS;
    CHECK_OK(sa_signal_send(t[k].od, SIGHUP));
    sent[k]++;
    if (0 == i % 8) {
      msleep(1);
    }
  }
  msleep(50);
  __atomic_store_n(&storm_stop, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < TARGETS; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(got, 0);
  for (int i = 0; i < TARGETS; i++) {
    CHECK_LE(got_by[i + 1], sent[i]);
    if (sent[i]) {
      CHECK_GE(got_by[i + 1], 1);
    }
  }
}

static u32 fork_stop;
static u64 fork_marker;

static int fork_churn_fn(void *arg) {
  while (!__atomic_load_n(&fork_stop, __ATOMIC_ACQUIRE)) {
    struct thread t;
    if (ERROR_SUCCESS == thread_create(&t, leaf_fn, (void *)1)) {
      u8 code = 0;
      UNUSED(waitod(t.od, &code, NULL));
      close(t.od);
      thread_free(&t);
    }
    u64 *p;
    if (ERROR_SUCCESS == sa_mmap(NULL, 0x4000, PROT_READ | PROT_WRITE,
                                 MAP_ANONYMOUS | MAP_PRIVATE, 0, 0,
                                 (void **)&p)) {
      p[0] = 1;
      p[1024] = 2;
      UNUSED(sa_munmap(p, 0x4000));
    }
  }
  return 0;
}

static int forked_check(void *arg) {
  return (u64)arg == fork_marker ? 0 : 1;
}

STRESS_TEST(fork_while_siblings_churn) {
  struct thread t[3];
  for (int i = 0; i < 3; i++) {
    REQUIRE_OK(thread_create(&t[i], fork_churn_fn, NULL));
  }
  for (u64 i = 0; i < test_scale(20); i++) {
    fork_marker = 0xF00D0000 + i;
    CHECK_EQ(reap_within(test_spawn(forked_check, (void *)fork_marker), 10000),
             0);
  }
  __atomic_store_n(&fork_stop, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < 3; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
}

static u32 never;

static int parked_fn(void *arg) {
  UNUSED(futex_wait(&never, 0, NULL));
  return 0;
}

static volatile u32 never_set;

static int spinning_fn(void *arg) {
  while (!never_set) {
  }
  return 0;
}

static int creating_child(void *arg) {
  static struct thread t[32];
  for (int i = 0; i < 32; i++) {
    UNUSED(thread_create(&t[i], (i & 1) ? spinning_fn : parked_fn, NULL));
  }
  UNUSED(futex_wait(&never, 0, NULL));
  return 1;
}

STRESS_TEST(kill_during_thread_creation) {
  u64 state = test_seed();
  for (u64 i = 0; i < test_scale(10); i++) {
    int child = test_spawn(creating_child, NULL);
    msleep(test_rand(&state) % 20);
    CHECK_OK(sa_process_kill(child));
    CHECK_EQ(reap_within(child, 10000), 137);
  }
}
