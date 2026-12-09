// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "mem.h"

#define MAX_LIVE 8

struct live {
  char *addr;
  size_t length;
  u64 seed;
};

static u64 churn(uint64_t *rng, u64 rounds, u64 salt) {
  struct live live[MAX_LIVE] = {0};
  u64 bad = 0;
  for (u64 i = 0; i < rounds; i++) {
    struct live *l = &live[test_rand(rng) % MAX_LIVE];
    if (l->addr) {
      if (mem_verify(l->addr, l->length, l->seed) >= 0) {
        bad++;
      }
      size_t pages = l->length / PAGE;
      if (pages > 2 && test_rand(rng) % 2) {
        size_t cut = 1 + test_rand(rng) % (pages - 2);
        if (ERROR_SUCCESS != sa_munmap(l->addr + cut * PAGE, PAGE)) {
          bad++;
        }
        if (mem_verify(l->addr, cut * PAGE, l->seed) >= 0) {
          bad++;
        }
      }
      if (ERROR_SUCCESS != sa_munmap(l->addr, l->length)) {
        bad++;
      }
      l->addr = NULL;
      continue;
    }
    size_t pages = 1 + test_rand(rng) % 64;
    if (0 == test_rand(rng) % 16) {
      pages = 512;
    }
    int flags = (test_rand(rng) % 4) ? MEM_ANON : MEM_SHARED_ANON;
    void *p = NULL;
    if (ERROR_SUCCESS !=
        sa_mmap(NULL, pages * PAGE, MEM_RW, flags, -1, 0, &p)) {
      bad++;
      continue;
    }
    l->addr = p;
    l->length = pages * PAGE;
    l->seed = salt ^ (i << 20);
    mem_fill(l->addr, l->length, l->seed);
  }
  for (int i = 0; i < MAX_LIVE; i++) {
    if (live[i].addr) {
      if (mem_verify(live[i].addr, live[i].length, live[i].seed) >= 0) {
        bad++;
      }
      UNUSED(sa_munmap(live[i].addr, live[i].length));
    }
  }
  return bad;
}

static int churn_child(void *arg) {
  uint64_t rng = test_seed() ^ (u64)(uptr)arg;
  u64 bad = churn(&rng, test_scale(300), (u64)(uptr)arg << 40);
  CHECK_EQ(bad, 0);
  return 0;
}

STRESS_TEST(stress_mmap_churn_processes) {
  enum { N = 4 };
  int children[N];
  for (int i = 0; i < N; i++) {
    children[i] = test_spawn(churn_child, (void *)(uptr)(i + 1));
  }
  for (int i = 0; i < N; i++) {
    CHECK_EQ(test_wait(children[i], 120000), 0);
  }
}

struct churn_thread {
  struct mem_thread t;
  u64 salt;
  u64 rounds;
  volatile u64 bad;
};

static void churn_thread_fn(void *arg) {
  struct churn_thread *c = arg;
  uint64_t rng = c->salt * 0x9e3779b97f4a7c15ull;
  c->bad = churn(&rng, c->rounds, c->salt << 40);
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

TEST_CASE(mmap_churn_threads, 60000, 0) {
  enum { N = 4 };
  struct churn_thread threads[N];
  for (int i = 0; i < N; i++) {
    threads[i].salt = test_seed() + i + 1;
    threads[i].rounds = test_scale(200);
    threads[i].bad = 0;
    REQUIRE(mem_thread_start_fn(&threads[i].t, churn_thread_fn, &threads[i]));
  }
  for (int i = 0; i < N; i++) {
    mem_thread_join(&threads[i].t);
    CHECK_MSG(0 == threads[i].bad, "thread %d saw %llu bad mappings", i,
              (unsigned long long)threads[i].bad);
  }
}

#define COUNTERS 8

struct counting {
  volatile u64 *counters;
  u64 rounds;
};

static void count(struct counting *c) {
  for (u64 i = 0; i < c->rounds; i++) {
    __atomic_fetch_add(&c->counters[i % COUNTERS], 1, __ATOMIC_RELAXED);
  }
}

static int counting_child(void *arg) {
  count(arg);
  return 0;
}

static void counting_thread(void *arg) {
  count(arg);
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

TEST_CASE(shared_atomics_across_processes_and_threads, 60000, 0) {
  volatile u64 *counters = mem_map_flags(PAGE, MEM_SHARED_ANON);
  struct counting c = {counters, test_scale(40000)};
  enum { CHILDREN = 3, THREADS = 2 };
  int children[CHILDREN];
  for (int i = 0; i < CHILDREN; i++) {
    children[i] = test_spawn(counting_child, &c);
  }
  struct mem_thread threads[THREADS];
  for (int i = 0; i < THREADS; i++) {
    REQUIRE(mem_thread_start_fn(&threads[i], counting_thread, &c));
  }
  count(&c);
  for (int i = 0; i < THREADS; i++) {
    mem_thread_join(&threads[i]);
  }
  for (int i = 0; i < CHILDREN; i++) {
    CHECK_EQ(test_wait(children[i], 60000), 0);
  }
  u64 want = (CHILDREN + THREADS + 1) * (c.rounds / COUNTERS);
  for (int i = 0; i < COUNTERS; i++) {
    u64 extra = (u64)i < c.rounds % COUNTERS ? CHILDREN + THREADS + 1 : 0;
    CHECK_EQ(counters[i], want + extra);
  }
}

struct racer {
  char *page;
  int reader;
  volatile u32 stop;
  volatile u64 calls;
  volatile u64 refused;
  volatile u64 unexpected;
  volatile err_t last_unexpected;
};

static void racer_fn(void *arg) {
  struct racer *r = arg;
  while (0 == __atomic_load_n(&r->stop, __ATOMIC_ACQUIRE)) {
    err_t e = syscall(SYS_UPTIME, (u64)r->page + 64, 0, 0, 0, 0);
    u64 len = 0, count = 0;
    struct timespec timeout = {.tv_nsec = 2000000};
    err_t f = syscall_long(SYS_IPC_RECV, (u64)r->reader, (u64)r->page + 128,
                           256, (u64)&len, 0, 0, (u64)&count, (u64)&timeout, 0,
                           0);
    r->calls += 2;
    if (ERROR_INVALID_USER_MEMORY == e) {
      r->refused++;
    } else if (ERROR_SUCCESS != e) {
      r->unexpected++;
      r->last_unexpected = e;
    }
    if (ERROR_INVALID_USER_MEMORY == f) {
      r->refused++;
    } else if (ERROR_SUCCESS != f && ERROR_TIMEOUT != f &&
               ERROR_READ_WOULD_BLOCK != f) {
      r->unexpected++;
      r->last_unexpected = f;
    }
  }
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

TEST_CASE(userptr_unmap_race_with_sibling, 60000, 0) {
  struct racer r = {0};
  int w;
  REQUIRE_OK(sa_channel(&r.reader, &w));
  r.page = mem_map(PAGE);
  struct mem_thread t;
  REQUIRE(mem_thread_start_fn(&t, racer_fn, &r));
  u64 rounds = test_scale(3000);
  char msg[200];
  memset(msg, 0x42, sizeof(msg));
  for (u64 i = 0; i < rounds; i++) {
    UNUSED(sa_ipc_send(w, msg, sizeof(msg), NULL, 0, NULL, 0));
    REQUIRE_OK(sa_munmap(r.page, PAGE));
    void *out = NULL;
    REQUIRE_OK(mem_map_fixed(r.page, PAGE, MEM_ANON, &out));
  }
  __atomic_store_n(&r.stop, 1, __ATOMIC_RELEASE);
  mem_thread_join(&t);
  CHECK_MSG(0 == r.unexpected, "%llu unexpected results, last %s (%d)",
            (unsigned long long)r.unexpected, error_name(r.last_unexpected),
            r.last_unexpected);
  CHECK_GT(r.calls, 0);
  close(r.reader);
  close(w);
}

struct shm_worker {
  int od;
  u32 id;
  u64 rounds;
};

#define SHM_PAGES 32

static int shm_worker(void *arg) {
  struct shm_worker *w = arg;
  uint64_t rng = test_seed() ^ w->id;
  for (u64 i = 1; i <= w->rounds; i++) {
    size_t first = test_rand(&rng) % SHM_PAGES;
    size_t count = 1 + test_rand(&rng) % (SHM_PAGES - first);
    void *a = NULL, *b = NULL;
    if (ERROR_SUCCESS != sa_mmap(NULL, count * PAGE, MEM_RW, MAP_SHARED, w->od,
                                 first * PAGE, &a) ||
        ERROR_SUCCESS != sa_mmap(NULL, PAGE, MEM_RW, MAP_SHARED, w->od,
                                 (first + count - 1) * PAGE, &b)) {
      return 10;
    }
    volatile u64 *words = a;
    volatile u64 *last = b;
    for (size_t p = 0; p < count; p++) {
      words[p * PAGE / 8 + w->id] = i;
    }
    if (last[w->id] != i) {
      return 11;
    }
    if (ERROR_SUCCESS != sa_munmap(a, count * PAGE) ||
        ERROR_SUCCESS != sa_munmap(b, PAGE)) {
      return 12;
    }
  }
  return 0;
}

STRESS_TEST(stress_shm_map_unmap_across_processes) {
  int od = -1;
  REQUIRE_OK(sa_shm_create(SHM_PAGES * PAGE, &od));
  // Backs the whole object first, so no worker's map grows its frame table.
  void *whole = NULL;
  REQUIRE_OK(sa_mmap(NULL, SHM_PAGES * PAGE, MEM_RW, MAP_SHARED, od, 0, &whole));
  enum { N = 4 };
  struct shm_worker workers[N];
  int children[N];
  for (int i = 0; i < N; i++) {
    workers[i] = (struct shm_worker){od, (u32)i, test_scale(200)};
    children[i] = test_spawn(shm_worker, &workers[i]);
  }
  close(od);
  for (int i = 0; i < N; i++) {
    CHECK_EQ(test_wait(children[i], 120000), 0);
  }
  CHECK_OK(sa_munmap(whole, SHM_PAGES * PAGE));
}

static int exhaust_child(void *arg) {
  int a = *(int *)arg;
  void *v = NULL;
  if (ERROR_SUCCESS != sa_mmap_from(a, NULL, 8 * MIB, MEM_RW, MEM_ANON, -1, 0,
                                    &v)) {
    return 70;
  }
  return mem_touch_here(v, 8 * MIB);
}

static size_t commit_all(int a) {
  void *v = NULL;
  if (ERROR_SUCCESS !=
      sa_mmap_from(a, NULL, 4 * MIB, MEM_RW, MEM_ANON, -1, 0, &v)) {
    return 0;
  }
  size_t n = 0;
  while (n < 4 * MIB / PAGE &&
         ERROR_SUCCESS == syscall(SYS_UPTIME, (u64)v + n * PAGE, 0, 0, 0, 0)) {
    n++;
  }
  UNUSED(sa_munmap(v, 4 * MIB));
  return n;
}

STRESS_TEST(stress_exhaustion_then_recovery) {
  int a = mem_mint(ALLOC_TIER_BEST_EFFORT, 64 * MIB, 512);
  size_t baseline = commit_all(a);
  CHECK_GT(baseline, 400);
  u64 rounds = test_scale(4);
  for (u64 i = 0; i < rounds; i++) {
    enum { N = 3 };
    int children[N];
    for (int j = 0; j < N; j++) {
      children[j] = test_spawn(exhaust_child, &a);
    }
    for (int j = 0; j < N; j++) {
      int code = test_wait(children[j], 60000);
      CHECK_MSG(MEM_FAULTED == code || 70 == code, "round %llu child %d: %d",
                (unsigned long long)i, j, code);
    }
    size_t again = commit_all(a);
    CHECK_MSG(again + 2 >= baseline, "round %llu: %zu pages, first %zu",
              (unsigned long long)i, again, baseline);
  }
  close(a);
}

struct forker {
  volatile u32 stop;
  volatile u64 bad;
};

static void map_spinner(void *arg) {
  struct forker *f = arg;
  while (0 == __atomic_load_n(&f->stop, __ATOMIC_ACQUIRE)) {
    void *p = NULL;
    if (ERROR_SUCCESS != sa_mmap(NULL, 16 * PAGE, MEM_RW, MEM_ANON, -1, 0, &p)) {
      f->bad++;
      continue;
    }
    memset(p, 0x6d, 16 * PAGE);
    if (ERROR_SUCCESS != sa_munmap(p, 16 * PAGE)) {
      f->bad++;
    }
  }
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

static char *stable;

static int stable_child(void *arg) {
  (void)arg;
  return mem_verify(stable, 64 * PAGE, 99) < 0 ? 0 : 1;
}

STRESS_TEST(stress_fork_while_a_sibling_maps) {
  stable = mem_map(64 * PAGE);
  mem_fill(stable, 64 * PAGE, 99);
  struct forker f = {0};
  struct mem_thread t;
  REQUIRE(mem_thread_start_fn(&t, map_spinner, &f));
  u64 rounds = test_scale(30);
  for (u64 i = 0; i < rounds; i++) {
    CHECK_EQ(test_wait(test_spawn(stable_child, NULL), 20000), 0);
  }
  __atomic_store_n(&f.stop, 1, __ATOMIC_RELEASE);
  mem_thread_join(&t);
  CHECK_EQ(f.bad, 0);
  CHECK_EQ(mem_verify(stable, 64 * PAGE, 99), -1);
}
