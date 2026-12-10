// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Opens that reach the filesystem server while its block cache holds none of
// the directory: each one waits on the disk, and others run in between.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

#define FILLERS 300
#define FILLER_NAME 120
// Larger than the server's block cache several times over.
#define EVICT_BYTES (12u << 20)
#define RACERS_MAX 24

#define EXIT_WON 0
#define EXIT_EEXIST 2

struct gate {
  volatile uint32_t ready;
  volatile uint32_t arm;
  volatile uint32_t spinning;
  volatile uint32_t go;
};

struct cold {
  char dir[FS_PATH];
  char big[FS_PATH];
  char evict[FS_PATH];
  struct gate *gate;
};

struct racer {
  struct cold *cold;
  char path[FS_PATH];
  int flags;
  int id;
};

static void filler_name(char *out, int i) {
  memset(out, 'a' + i % 26, FILLER_NAME);
  snprintf(out, FILLER_NAME, "filler-%04d", i);
  out[strlen(out)] = '_';
  out[FILLER_NAME] = '\0';
}

// A directory of several blocks with room in its first one, beside a file
// big enough to push it out of the cache.
static void cold_setup(struct cold *c, const char *tag) {
  scratch_make(c->dir, sizeof(c->dir), tag);
  path_join(c->big, sizeof(c->big), c->dir, "big");
  path_join(c->evict, sizeof(c->evict), c->dir, "evict.bin");
  REQUIRE_POSIX(mkdir(c->big, 0755));

  char name[FILLER_NAME + 1], path[FS_PATH * 2];
  for (int i = 0; i < FILLERS; i++) {
    filler_name(name, i);
    snprintf(path, sizeof(path), "%s/%s", c->big, name);
    REQUIRE(make_file(path, "x", 1));
  }
  for (int i = 0; i < 3; i++) {
    filler_name(name, i);
    snprintf(path, sizeof(path), "%s/%s", c->big, name);
    REQUIRE_POSIX(unlink(path));
  }

  static uint8_t buf[65536];
  int fd = open(c->evict, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE(-1 != fd);
  for (size_t off = 0; off < EVICT_BYTES; off += sizeof(buf)) {
    pattern_fill(buf, sizeof(buf), 77, off);
    REQUIRE(write_all(fd, buf, sizeof(buf)));
  }
  REQUIRE_POSIX(fsync(fd));
  close(fd);

  c->gate = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  REQUIRE(MAP_FAILED != (void *)c->gate);
}

static void cold_evict(struct cold *c) {
  static uint8_t buf[65536];
  sync();
  int fd = open(c->evict, O_RDONLY);
  REQUIRE(-1 != fd);
  size_t total = 0;
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf))) > 0) {
    total += (size_t)n;
  }
  close(fd);
  REQUIRE_EQ(total, EVICT_BYTES);
}

static int racer_open(void *arg) {
  struct racer *r = arg;
  struct gate *g = r->cold->gate;
  __atomic_fetch_add(&g->ready, 1, __ATOMIC_SEQ_CST);
  // Asleep while the parent empties the cache, spinning only for the start.
  while (!__atomic_load_n(&g->arm, __ATOMIC_SEQ_CST)) {
    sleep_ms(1);
  }
  __atomic_fetch_add(&g->spinning, 1, __ATOMIC_SEQ_CST);
  while (!__atomic_load_n(&g->go, __ATOMIC_SEQ_CST)) {
  }
  int fd = open(r->path, r->flags, 0644);
  if (-1 == fd) {
    return EEXIST == errno ? EXIT_EEXIST : errno_code(-1);
  }
  char byte = (char)('A' + r->id);
  if ((r->flags & O_ACCMODE) != O_RDONLY &&
      1 != pwrite(fd, &byte, 1, r->id)) {
    return errno_code(-1);
  }
  close(fd);
  return EXIT_WON;
}

// Runs n racers released together; codes[i] is racer i's exit code.
static void race(struct cold *c, struct racer *r, int n, int *codes) {
  int child[RACERS_MAX];
  memset(c->gate, 0, sizeof(*c->gate));
  for (int i = 0; i < n; i++) {
    r[i].cold = c;
    r[i].id = i;
    child[i] = test_spawn(racer_open, &r[i]);
  }
  uint64_t start = test_now_ns();
  while (__atomic_load_n(&c->gate->ready, __ATOMIC_SEQ_CST) < (uint32_t)n &&
         elapsed_ms(start) < 5000) {
    sleep_ms(1);
  }
  cold_evict(c);
  __atomic_store_n(&c->gate->arm, 1, __ATOMIC_SEQ_CST);
  start = test_now_ns();
  while (__atomic_load_n(&c->gate->spinning, __ATOMIC_SEQ_CST) < (uint32_t)n &&
         elapsed_ms(start) < 5000) {
  }
  __atomic_store_n(&c->gate->go, 1, __ATOMIC_SEQ_CST);
  for (int i = 0; i < n; i++) {
    codes[i] = test_wait(child[i], 20000);
  }
}

static int count_name(const char *dir, const char *name) {
  size_t count = 0;
  int dots = 0;
  char **names = list_dir(dir, &count, &dots);
  if (!names) {
    return -1;
  }
  int hits = 0;
  for (size_t i = 0; i < count; i++) {
    hits += 0 == strcmp(names[i], name);
  }
  free_list(names, count);
  return hits;
}

TEST_CASE(creat_excl_race_in_a_cold_directory_has_one_winner, 120000, 0) {
  struct cold c;
  cold_setup(&c, "coldexcl");
  int rounds = (int)test_scale(4);
  for (int round = 0; round < rounds && 0 == test_failures(); round++) {
    enum { N = 6 };
    struct racer r[N];
    int codes[N];
    char name[32];
    snprintf(name, sizeof(name), "race-%d", round);
    for (int i = 0; i < N; i++) {
      snprintf(r[i].path, sizeof(r[i].path), "%s/%s", c.big, name);
      r[i].flags = O_WRONLY | O_CREAT | O_EXCL;
    }
    race(&c, r, N, codes);
    int won = 0, lost = 0;
    for (int i = 0; i < N; i++) {
      won += EXIT_WON == codes[i];
      lost += EXIT_EEXIST == codes[i];
      CHECK_MSG(EXIT_WON == codes[i] || EXIT_EEXIST == codes[i],
                "round %d racer %d exited %d (errno %d)", round, i, codes[i],
                code_errno(codes[i]));
    }
    CHECK_MSG(1 == won, "round %d: %d of %d O_EXCL creates succeeded", round,
              won, N);
    CHECK_MSG(1 == count_name(c.big, name),
              "round %d: the directory lists \"%s\" %d times", round, name,
              count_name(c.big, name));
  }
  scratch_done(c.dir);
}

TEST_CASE(creat_race_in_a_cold_directory_makes_one_file, 120000, 0) {
  struct cold c;
  cold_setup(&c, "coldcreat");
  int rounds = (int)test_scale(4);
  for (int round = 0; round < rounds && 0 == test_failures(); round++) {
    enum { N = 6 };
    struct racer r[N];
    int codes[N];
    char name[32], path[FS_PATH];
    snprintf(name, sizeof(name), "shared-%d", round);
    snprintf(path, sizeof(path), "%s/%s", c.big, name);
    for (int i = 0; i < N; i++) {
      snprintf(r[i].path, sizeof(r[i].path), "%s", path);
      r[i].flags = O_WRONLY | O_CREAT;
    }
    race(&c, r, N, codes);
    for (int i = 0; i < N; i++) {
      CHECK_MSG(EXIT_WON == codes[i], "round %d racer %d exited %d (errno %d)",
                round, i, codes[i], code_errno(codes[i]));
    }
    CHECK_MSG(1 == count_name(c.big, name),
              "round %d: the directory lists \"%s\" %d times", round, name,
              count_name(c.big, name));
    // Every racer wrote its own byte into what should be one file.
    check_file(path, "ABCDEF", N);
  }
  scratch_done(c.dir);
}

TEST_CASE(concurrent_cold_opens_all_succeed, 120000, 0) {
  struct cold c;
  cold_setup(&c, "coldopen");
  int rounds = (int)test_scale(3);
  for (int round = 0; round < rounds && 0 == test_failures(); round++) {
    enum { N = RACERS_MAX };
    static struct racer r[N];
    int codes[N];
    char name[FILLER_NAME + 1];
    for (int i = 0; i < N; i++) {
      filler_name(name, 10 + i * 5);
      snprintf(r[i].path, sizeof(r[i].path), "%s/%s", c.big, name);
      r[i].flags = O_RDONLY;
    }
    race(&c, r, N, codes);
    int failed = 0;
    for (int i = 0; i < N; i++) {
      failed += EXIT_WON != codes[i];
      CHECK_MSG(EXIT_WON == codes[i],
                "round %d: open of an existing file exited %d: %s (errno %d)",
                round, codes[i], strerror(code_errno(codes[i])),
                code_errno(codes[i]));
    }
    CHECK_MSG(0 == failed, "round %d: %d of %d opens failed", round, failed,
              N);
  }
  scratch_done(c.dir);
}

#define EVICT_BLOCK 4096u
// A little more than the server's cache holds, so every step evicts.
#define EVICT_SET 1200u

static void stamp_fill(uint8_t *buf, uint32_t block, uint32_t version) {
  uint64_t salt = ((uint64_t)block << 32) | version;
  pattern_fill(buf, EVICT_BLOCK, salt, 0);
}

static void stamp_write(int fd, const uint8_t *buf, uint32_t block) {
  ssize_t n = pwrite(fd, buf, EVICT_BLOCK, (off_t)block * EVICT_BLOCK);
  if (EVICT_BLOCK != n) {
    CHECK_MSG(false, "pwrite of block %u: %zd, %s (errno %d)", block, n,
              strerror(errno), errno);
    test_abort();
  }
}

// Rewrites a set of blocks round and round, reading back the block written
// `lag` steps ago: across the sweep of lags that is one still cached, one
// being written back, and one long since on disk.
TEST_CASE(overwrites_survive_cache_eviction, 240000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  static uint32_t version[EVICT_SET];
  static uint8_t buf[EVICT_BLOCK], want[EVICT_BLOCK];
  scratch_make(dir, sizeof(dir), "evict");
  path_join(path, sizeof(path), dir, "f");
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  REQUIRE(-1 != fd);
  for (uint32_t b = 0; b < EVICT_SET; b++) {
    stamp_fill(buf, b, 0);
    stamp_write(fd, buf, b);
  }

  uint32_t passes = (uint32_t)test_scale(24);
  uint32_t next = 1;
  for (uint32_t pass = 0; pass < passes && 0 == test_failures(); pass++) {
    uint32_t lag = 940 + (pass * 97) % 120;
    for (uint32_t b = 0; b < EVICT_SET && 0 == test_failures(); b++) {
      version[b] = next++;
      stamp_fill(buf, b, version[b]);
      stamp_write(fd, buf, b);
      uint32_t r = (b + EVICT_SET - lag) % EVICT_SET;
      REQUIRE_EQ(pread(fd, buf, EVICT_BLOCK, (off_t)r * EVICT_BLOCK),
                 EVICT_BLOCK);
      stamp_fill(want, r, version[r]);
      if (0 != memcmp(buf, want, EVICT_BLOCK)) {
        uint32_t older = 0;
        bool is_older = false;
        for (uint32_t v = 0; v < version[r] && !is_older; v++) {
          stamp_fill(want, r, v);
          if (0 == memcmp(buf, want, EVICT_BLOCK)) {
            older = v;
            is_older = true;
          }
        }
        CHECK_MSG(false,
                  "pass %u lag %u: block %u read back %s (version %u), want "
                  "version %u",
                  pass, lag, r, is_older ? "an older write" : "foreign bytes",
                  older, version[r]);
      }
    }
  }
  close(fd);

  // And all of it after the cache has turned over once more.
  fd = open(path, O_RDONLY);
  REQUIRE(-1 != fd);
  for (uint32_t b = 0; b < EVICT_SET; b++) {
    REQUIRE_EQ(pread(fd, buf, EVICT_BLOCK, (off_t)b * EVICT_BLOCK),
               EVICT_BLOCK);
    stamp_fill(want, b, version[b]);
    if (0 != memcmp(buf, want, EVICT_BLOCK)) {
      CHECK_MSG(false, "final read: block %u is not its last write", b);
      break;
    }
  }
  close(fd);
  scratch_done(dir);
}
