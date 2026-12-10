// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mem.h"

#define WORDS (PAGE / 8)

static void fill_words(volatile u64 *w, size_t words, u64 value) {
  for (size_t k = 0; k < words; k++) {
    w[k] = value;
  }
}

static bool words_are(volatile const u64 *w, size_t words, u64 value) {
  for (size_t k = 0; k < words; k++) {
    if (w[k] != value) {
      return false;
    }
  }
  return true;
}

static u64 page_hash(volatile const u64 *w) {
  u64 h = 0xcbf29ce484222325ull;
  for (size_t k = 0; k < WORDS; k++) {
    h = (h ^ w[k]) * 0x100000001b3ull;
  }
  return h;
}

// --- threads writing while the main thread forks ---

enum {
  RACE_WRITERS = 3,
  RACE_PAGES = 16,
  RACE_KERNEL_PAGE0 = RACE_WRITERS * RACE_PAGES,
  RACE_TOTAL = RACE_KERNEL_PAGE0 + RACE_PAGES,
  RACE_MSG_WORDS = 32,
};

struct race_writer {
  struct mem_thread t;
  volatile u64 *pages;
  volatile u32 *stop;
  int reader, writer;
  volatile u64 passes;
  volatile u64 bad;
  volatile u64 bad_page, bad_want, bad_got;
  u64 final[RACE_PAGES];
};

static void race_bad(struct race_writer *w, u64 page, u64 want, u64 got) {
  if (0 == w->bad++) {
    w->bad_page = page;
    w->bad_want = want;
    w->bad_got = got;
  }
}

// Each page goes from all c to all c + 1, word 0 first.
static void race_user_writer(void *arg) {
  struct race_writer *w = arg;
  u64 counter[RACE_PAGES] = {0};
  while (0 == __atomic_load_n(w->stop, __ATOMIC_ACQUIRE)) {
    for (u64 p = 0; p < RACE_PAGES; p++) {
      volatile u64 *page = w->pages + p * WORDS;
      for (size_t k = 0; k < WORDS; k++) {
        if (page[k] != counter[p]) {
          race_bad(w, p, counter[p], page[k]);
          break;
        }
      }
      counter[p]++;
      fill_words(page, WORDS, counter[p]);
    }
    w->passes++;
  }
  memcpy(w->final, counter, sizeof(counter));
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

// The same, but the kernel does the writing, by receiving into the page.
static void race_kernel_writer(void *arg) {
  struct race_writer *w = arg;
  u64 seq = 0;
  u64 msg[RACE_MSG_WORDS];
  while (0 == __atomic_load_n(w->stop, __ATOMIC_ACQUIRE)) {
    seq++;
    for (size_t k = 0; k < RACE_MSG_WORDS; k++) {
      msg[k] = seq;
    }
    for (u64 p = 0; p < RACE_PAGES; p++) {
      volatile u64 *page = w->pages + p * WORDS;
      if (!words_are(page, RACE_MSG_WORDS, seq - 1)) {
        race_bad(w, p, seq - 1, page[0]);
      }
      u64 len = 0;
      err_t e;
      if (ERROR_SUCCESS != (e = sa_ipc_send(w->writer, msg, sizeof(msg), NULL,
                                            0, NULL, TIMEOUT_IPC_FOREVER)) ||
          ERROR_SUCCESS !=
              (e = sa_ipc_recv(w->reader, (void *)page, sizeof(msg), &len, NULL,
                               0, NULL, TIMEOUT_IPC_FOREVER))) {
        race_bad(w, p, ERROR_SUCCESS, (u64)e);
        continue;
      }
      if (!words_are(page, RACE_MSG_WORDS, seq)) {
        race_bad(w, p, seq, page[0]);
      }
    }
    w->passes++;
  }
  w->final[0] = seq;
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

struct race_view {
  volatile u64 *region;
  u64 hash[RACE_TOTAL];
  u64 written;
  u64 tag;
};

static volatile u64 *race_page(volatile u64 *region, u64 p) {
  return region + p * WORDS;
}

// Both holders' writes land on their own side only.
static int race_write_some(struct race_view *v, uint64_t *rng, bool all) {
  for (u64 p = 0; p < RACE_TOTAL; p++) {
    if (!(v->written & (1ull << p)) && (all || test_rand(rng) % 2)) {
      fill_words(race_page(v->region, p), WORDS, v->tag ^ p);
      v->written |= 1ull << p;
    }
  }
  for (u64 p = 0; p < RACE_TOTAL; p++) {
    volatile u64 *page = race_page(v->region, p);
    if (v->written & (1ull << p) ? !words_are(page, WORDS, v->tag ^ p)
                                 : page_hash(page) != v->hash[p]) {
      return 1;
    }
  }
  return 0;
}

static int race_grandchild(void *arg) {
  struct race_view *v = arg;
  uint64_t rng = test_now_ns();
  // What the child wrote before the fork is ours now too.
  for (u64 p = 0; p < RACE_TOTAL; p++) {
    if (v->written & (1ull << p)) {
      v->hash[p] = page_hash(race_page(v->region, p));
    }
  }
  v->written = 0;
  v->tag = 0xd00d000000000000ull;
  return race_write_some(v, &rng, false) ? 30 : 0;
}

static int race_child(void *arg) {
  struct race_view v = {.region = arg, .written = 0};
  v.tag = 0xc0de000000000000ull;
  for (u64 p = 0; p < RACE_TOTAL; p++) {
    volatile u64 *page = race_page(v.region, p);
    if (p < RACE_KERNEL_PAGE0) {
      if (page[0] - page[WORDS - 1] > 1) {
        return 1;
      }
      for (size_t k = 1; k < WORDS; k++) {
        if (page[k] > page[k - 1]) {
          return 2;
        }
      }
    } else if (!words_are(page, RACE_MSG_WORDS, page[0])) {
      return 3;
    }
    v.hash[p] = page_hash(page);
  }
  u64 until = test_now_ns() + 1000000;
  while (test_now_ns() < until) {
  }
  for (u64 p = 0; p < RACE_TOTAL; p++) {
    if (page_hash(race_page(v.region, p)) != v.hash[p]) {
      return 4;
    }
  }
  uint64_t rng = test_now_ns();
  if (race_write_some(&v, &rng, false)) {
    return 5;
  }
  int grandchild = -1;
  if (0 == test_rand(&rng) % 3) {
    grandchild = test_spawn(race_grandchild, &v);
  }
  if (race_write_some(&v, &rng, true)) {
    return 6;
  }
  if (-1 != grandchild) {
    int code = test_wait(grandchild, 20000);
    if (0 != code) {
      return 100 + code;
    }
  }
  return 0;
}

TEST_CASE(fork_cow_writers_race_forks, 60000, 0) {
  volatile u64 *region = mem_map(RACE_TOTAL * PAGE);
  volatile u32 stop = 0;
  struct race_writer w[RACE_WRITERS + 1];
  memset(w, 0, sizeof(w));
  for (int i = 0; i <= RACE_WRITERS; i++) {
    w[i].pages = race_page(region, (u64)i * RACE_PAGES);
    w[i].stop = &stop;
  }
  REQUIRE_OK(sa_channel(&w[RACE_WRITERS].reader, &w[RACE_WRITERS].writer));
  for (int i = 0; i < RACE_WRITERS; i++) {
    REQUIRE(mem_thread_start_fn(&w[i].t, race_user_writer, &w[i]));
  }
  REQUIRE(mem_thread_start_fn(&w[RACE_WRITERS].t, race_kernel_writer,
                              &w[RACE_WRITERS]));
  u64 deadline = test_now_ns() + 5000000000ull;
  for (int i = 0; i <= RACE_WRITERS; i++) {
    while (0 == w[i].passes && test_now_ns() < deadline) {
      msleep(1);
    }
  }
  u64 rounds = test_scale(30);
  for (u64 r = 0; r < rounds; r++) {
    int code = test_wait(test_spawn(race_child, (void *)region), 30000);
    CHECK_MSG(0 == code, "round %llu: child exited %d", (unsigned long long)r,
              code);
  }
  __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
  for (int i = 0; i <= RACE_WRITERS; i++) {
    mem_thread_join(&w[i].t);
    CHECK_MSG(0 == w[i].bad,
              "writer %d: %llu bad, first page %llu want 0x%llx got 0x%llx", i,
              (unsigned long long)w[i].bad, (unsigned long long)w[i].bad_page,
              (unsigned long long)w[i].bad_want,
              (unsigned long long)w[i].bad_got);
    CHECK_GT(w[i].passes, 0);
  }
  for (int i = 0; i < RACE_WRITERS; i++) {
    for (u64 p = 0; p < RACE_PAGES; p++) {
      CHECK(words_are(w[i].pages + p * WORDS, WORDS, w[i].final[p]));
    }
  }
  for (u64 p = 0; p < RACE_PAGES; p++) {
    CHECK(words_are(w[RACE_WRITERS].pages + p * WORDS, RACE_MSG_WORDS,
                    w[RACE_WRITERS].final[0]));
  }
  close(w[RACE_WRITERS].reader);
  close(w[RACE_WRITERS].writer);
  CHECK_OK(sa_munmap((void *)region, RACE_TOTAL * PAGE));
}

// --- fork, exec and exit from parents with many scattered mappings ---

enum { STORM_PIECES = 256, STORM_BIG = 256, STORM_WORKERS = 3 };

struct storm {
  char **pieces;
  u64 *seeds;
  char *big;
  u64 big_seed;
};

static bool storm_verify(struct storm *s, const bool *gone) {
  for (int i = 0; i < STORM_PIECES; i++) {
    if (!(gone && gone[i]) &&
        -1 != mem_verify(s->pieces[i], PAGE, s->seeds[i])) {
      return false;
    }
  }
  return -1 == mem_verify(s->big, STORM_BIG * PAGE, s->big_seed);
}

static int storm_child(struct storm *s, int kind, uint64_t *rng) {
  char *argv[] = {"/bin/true", NULL};
  bool gone[STORM_PIECES] = {0};
  switch (kind) {
  case 0:
    return 0;
  case 1:
    execv(argv[0], argv);
    return 99;
  case 2:
    for (int i = 0; i < STORM_PIECES; i += 2) {
      s->seeds[i] ^= 0x5a5a000000000000ull;
      mem_fill(s->pieces[i], PAGE, s->seeds[i]);
    }
    return storm_verify(s, NULL) ? 0 : 2;
  default:
    for (int i = 0; i < STORM_PIECES; i++) {
      if (test_rand(rng) % 2) {
        if (ERROR_SUCCESS != sa_munmap(s->pieces[i], PAGE)) {
          return 3;
        }
        gone[i] = true;
      }
    }
    if (!storm_verify(s, gone)) {
      return 4;
    }
    int grandchild = -1;
    pid_t pid = fork_handle(&grandchild);
    if (-1 == pid) {
      return 5;
    }
    if (0 == pid) {
      execv(argv[0], argv);
      mem_raw_exit(99);
    }
    int code = test_wait(grandchild, 20000);
    return 0 == code ? 0 : 10 + code;
  }
}

static int storm_worker(void *arg) {
  u64 id = (u64)(uptr)arg;
  uint64_t rng = test_seed() ^ (id * 0x9e3779b97f4a7c15ull);
  struct storm s;
  s.pieces = mem_map(STORM_PIECES * sizeof(char *));
  s.seeds = mem_map(STORM_PIECES * sizeof(u64));
  for (int i = 0; i < STORM_PIECES; i++) {
    s.pieces[i] = mem_map(PAGE);
    s.seeds[i] = (id << 32) | (u64)i;
    mem_fill(s.pieces[i], PAGE, s.seeds[i]);
  }
  s.big = mem_map(STORM_BIG * PAGE);
  s.big_seed = id << 48;
  mem_fill(s.big, STORM_BIG * PAGE, s.big_seed);
  u64 rounds = test_scale(16);
  for (u64 r = 0; r < rounds; r++) {
    int kind = (int)(test_rand(&rng) % 4);
    int child = -1;
    pid_t pid = fork_handle(&child);
    if (-1 == pid) {
      return 50;
    }
    if (0 == pid) {
      mem_raw_exit((u64)storm_child(&s, kind, &rng));
    }
    for (int j = 0; j < 8; j++) {
      int k = (int)(test_rand(&rng) % STORM_PIECES);
      s.seeds[k] += 1ull << 20;
      mem_fill(s.pieces[k], PAGE, s.seeds[k]);
    }
    int code = test_wait(child, 30000);
    if (0 != code) {
      test_note("worker %llu round %llu kind %d: child exited %d",
                (unsigned long long)id, (unsigned long long)r, kind, code);
      return 60 + kind;
    }
    if (!storm_verify(&s, NULL)) {
      return 70 + kind;
    }
  }
  return 0;
}

TEST_CASE(fork_exec_exit_storm, 60000, 0) {
  int workers[STORM_WORKERS];
  for (int i = 0; i < STORM_WORKERS; i++) {
    workers[i] = test_spawn(storm_worker, (void *)(uptr)(i + 1));
  }
  for (int i = 0; i < STORM_WORKERS; i++) {
    CHECK_EQ(test_wait(workers[i], 300000), 0);
  }
}

// --- unmapping a page table down to its last entry ---

#define TABLE_SPAN ((size_t)2 * MIB)
#define TABLE_PAGES (TABLE_SPAN / PAGE)

struct last_reader {
  struct mem_thread t;
  volatile u64 *page;
  u64 value;
  volatile u32 stop;
  volatile u64 reads;
  volatile u64 bad;
};

static void last_reader_fn(void *arg) {
  struct last_reader *l = arg;
  while (0 == __atomic_load_n(&l->stop, __ATOMIC_ACQUIRE)) {
    if (!words_are(l->page, WORDS, l->value)) {
      l->bad++;
    }
    l->reads++;
  }
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

static u64 table_value(u64 round, u64 page) {
  return 0x7ab1e00000000000ull | (round << 16) | page;
}

static bool unmap_all_but(char *table, u64 keep, u64 round, uint64_t *rng) {
  u32 order[TABLE_PAGES];
  u32 n = 0;
  for (u32 p = 0; p < TABLE_PAGES; p++) {
    if (p != keep) {
      order[n++] = p;
    }
  }
  for (u32 i = n - 1; i > 0; i--) {
    u32 j = (u32)(test_rand(rng) % (i + 1));
    u32 t = order[i];
    order[i] = order[j];
    order[j] = t;
  }
  volatile u64 *last = (volatile u64 *)(table + keep * PAGE);
  for (u32 i = 0; i < n; i++) {
    if (ERROR_SUCCESS != sa_munmap(table + (size_t)order[i] * PAGE, PAGE)) {
      return false;
    }
    if (0 == i % 32 && !words_are(last, WORDS, table_value(round, keep))) {
      return false;
    }
  }
  return words_are(last, WORDS, table_value(round, keep));
}

struct table_job {
  char *table;
  u64 keep;
  u64 round;
};

static int table_child(void *arg) {
  struct table_job *j = arg;
  uint64_t rng = test_now_ns();
  return unmap_all_but(j->table, j->keep, j->round, &rng) ? 0 : 1;
}

TEST_CASE(pt_reclaim_keeps_the_last_page, 60000, 0) {
  uint64_t rng = test_seed();
  u64 rounds = test_scale(6);
  for (u64 r = 0; r < rounds; r++) {
    char *range = mem_free_range(2 * TABLE_SPAN);
    char *table =
        (char *)(((uptr)range + TABLE_SPAN - 1) & ~(uptr)(TABLE_SPAN - 1));
    REQUIRE_OK(mem_map_fixed(table, TABLE_SPAN, MEM_ANON, NULL));
    for (u64 p = 0; p < TABLE_PAGES; p++) {
      fill_words((volatile u64 *)(table + p * PAGE), WORDS, table_value(r, p));
    }
    struct table_job job = {table, test_rand(&rng) % TABLE_PAGES, r};
    if (r % 2) {
      CHECK_EQ(test_wait(test_spawn(table_child, &job), 30000), 0);
      for (u64 p = 0; p < TABLE_PAGES; p++) {
        if (!words_are((volatile u64 *)(table + p * PAGE), WORDS,
                       table_value(r, p))) {
          CHECK_MSG(false, "round %llu: page %llu changed under the child",
                    (unsigned long long)r, (unsigned long long)p);
          break;
        }
      }
    }
    struct last_reader l = {0};
    l.page = (volatile u64 *)(table + job.keep * PAGE);
    l.value = table_value(r, job.keep);
    REQUIRE(mem_thread_start_fn(&l.t, last_reader_fn, &l));
    u64 deadline = test_now_ns() + 10000000000ull;
    while (0 == l.reads && test_now_ns() < deadline) {
      msleep(1);
    }
    CHECK_MSG(unmap_all_but(table, job.keep, r, &rng),
              "round %llu: kept page %llu lost", (unsigned long long)r,
              (unsigned long long)job.keep);
    __atomic_store_n(&l.stop, 1, __ATOMIC_RELEASE);
    mem_thread_join(&l.t);
    CHECK_EQ(l.bad, 0);
    CHECK_GT(l.reads, 0);
    CHECK_OK(sa_munmap(table + job.keep * PAGE, PAGE));
    REQUIRE_OK(mem_map_fixed(table, TABLE_SPAN, MEM_ANON, NULL));
    CHECK(mem_all_zero(table, TABLE_SPAN));
    CHECK_OK(sa_munmap(table, TABLE_SPAN));
  }
}

// --- frames charged at a break go back to their allocator ---

enum { CHARGE_PAGES = 1024, CHARGE_LIMIT = 600 };

static size_t commit_all(int a) {
  void *v = NULL;
  if (ERROR_SUCCESS !=
      sa_mmap_from(a, NULL, CHARGE_PAGES * PAGE, MEM_RW, MEM_ANON, -1, 0, &v)) {
    return 0;
  }
  size_t n = 0;
  while (n < CHARGE_PAGES &&
         ERROR_SUCCESS == syscall(SYS_UPTIME, (u64)v + n * PAGE, 0, 0, 0, 0)) {
    n++;
  }
  UNUSED(sa_munmap(v, CHARGE_PAGES * PAGE));
  return n;
}

struct charge {
  int alloc;
  bool drop;
  u32 dropped;
};

static bool wait_flag(volatile u32 *flag) {
  u64 deadline = test_now_ns() + 10000000000ull;
  while (0 == __atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
    if (test_now_ns() > deadline) {
      return false;
    }
    msleep(1);
  }
  return true;
}

static int charge_a(void *arg) {
  struct charge *c = arg;
  char *r = mem_map(CHARGE_PAGES * PAGE);
  mem_fill(r, CHARGE_PAGES * PAGE, 7);
  pid_t pid = -1;
  int child = -1;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_fork_handle_from(c->alloc, &pid, &child))) {
    test_note("fork_from: %s (%d)", error_name(e), e);
    return 60;
  }
  if (0 == pid) {
    if (!wait_flag(&c->dropped)) {
      mem_raw_exit(70);
    }
    if (-1 != mem_verify(r, CHARGE_PAGES * PAGE, 7)) {
      mem_raw_exit(1);
    }
    mem_raw_exit((u64)mem_touch_here(r, CHARGE_PAGES * PAGE));
  }
  if (c->drop) {
    CHECK_OK(sa_munmap(r, CHARGE_PAGES * PAGE));
  }
  __atomic_store_n(&c->dropped, 1, __ATOMIC_RELEASE);
  int code = test_wait(child, 20000);
  if (!c->drop && -1 != mem_verify(r, CHARGE_PAGES * PAGE, 7)) {
    return 80;
  }
  return code;
}

TEST_CASE(fork_cow_charges_come_back, 60000, TEST_SERIAL) {
  int x = mem_mint(ALLOC_TIER_BEST_EFFORT, (u64)4 << 30, CHARGE_LIMIT);
  struct charge *c = mem_map_flags(PAGE, MEM_SHARED_ANON);
  // The first fork leaves x's kernel heap with pages it keeps.
  size_t baseline = 0;
  u64 rounds = test_scale(3);
  for (u64 r = 0; r <= rounds * 2; r++) {
    c->alloc = x;
    c->drop = r % 2;
    c->dropped = 0;
    int code = test_wait(test_spawn(charge_a, c), 30000);
    CHECK_MSG(MEM_FAULTED == code, "round %llu drop %d: %d",
              (unsigned long long)r, c->drop, code);
    size_t again = commit_all(x);
    if (0 == r) {
      baseline = again;
      CHECK_GT(baseline, CHARGE_LIMIT / 2);
      continue;
    }
    CHECK_MSG(again >= baseline, "round %llu: %zu pages, first %zu",
              (unsigned long long)r, again, baseline);
  }
  CHECK_OK(sa_munmap(c, PAGE));
  close(x);
}

// --- a tree of processes sharing, breaking and dropping the same frames ---

enum { TREE_PAGES = 128, TREE_DEPTH = 4 };

static char *tree_region;
static u64 tree_seeds[TREE_PAGES];

static bool tree_verify(void) {
  for (int p = 0; p < TREE_PAGES; p++) {
    if (-1 != mem_verify(tree_region + p * PAGE, PAGE, tree_seeds[p])) {
      return false;
    }
  }
  return true;
}

static void tree_rewrite(uint64_t *rng, u64 depth) {
  for (int p = 0; p < TREE_PAGES; p++) {
    if (0 == test_rand(rng) % 4) {
      tree_seeds[p] = test_rand(rng) ^ (depth << 56);
      mem_fill(tree_region + p * PAGE, PAGE, tree_seeds[p]);
    }
  }
}

static int tree_node(void *arg) {
  u64 depth = (u64)(uptr)arg;
  uint64_t rng = test_now_ns() ^ (depth << 32) ^ (u64)getpid();
  if (!tree_verify()) {
    return 1;
  }
  int kids[2] = {-1, -1};
  for (int i = 0; depth < TREE_DEPTH && i < 2; i++) {
    tree_rewrite(&rng, depth);
    kids[i] = test_spawn(tree_node, (void *)(uptr)(depth + 1));
  }
  tree_rewrite(&rng, depth);
  u64 until = test_now_ns() + test_rand(&rng) % 2000000;
  while (test_now_ns() < until) {
  }
  if (!tree_verify()) {
    return 2;
  }
  for (int i = 0; i < 2; i++) {
    if (-1 != kids[i]) {
      int code = test_wait(kids[i], 60000);
      if (0 != code) {
        return code < 100 ? 100 + code : code;
      }
    }
  }
  return tree_verify() ? 0 : 3;
}

STRESS_TEST(stress_cow_fork_tree) {
  tree_region = mem_map(TREE_PAGES * PAGE);
  uint64_t rng = test_seed();
  for (int p = 0; p < TREE_PAGES; p++) {
    tree_seeds[p] = test_rand(&rng);
    mem_fill(tree_region + p * PAGE, PAGE, tree_seeds[p]);
  }
  u64 rounds = test_scale(1);
  for (u64 r = 0; r < rounds; r++) {
    int code = tree_node((void *)(uptr)0);
    CHECK_MSG(0 == code, "tree %llu: %d", (unsigned long long)r, code);
  }
  CHECK_OK(sa_munmap(tree_region, TREE_PAGES * PAGE));
}
