// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

#define WORKERS_MAX 8

struct worker {
  char dir[FS_PATH];
  int id;
  uint64_t seed;
  uint64_t iterations;
};

static void workers_run(int (*fn)(void *), struct worker *w, int n,
                        uint64_t timeout_ms) {
  int child[WORKERS_MAX];
  for (int i = 0; i < n; i++) {
    child[i] = test_spawn(fn, &w[i]);
  }
  for (int i = 0; i < n; i++) {
    int code = test_wait(child[i], timeout_ms);
    CHECK_MSG(0 == code, "worker %d exited %d", i, code);
  }
}

static bool verify_file(const char *path, size_t size, uint64_t salt) {
  size_t n = 0;
  uint8_t *data = slurp(path, &n);
  if (!data) {
    CHECK_MSG(false, "read %s: %s (errno %d)", path, strerror(errno), errno);
    return false;
  }
  long long bad = pattern_find_mismatch(data, n, salt, 0);
  free(data);
  CHECK_MSG(n == size, "%s: %zu bytes, want %zu", path, n, size);
  CHECK_MSG(-1 == bad, "%s: byte %lld wrong", path, bad);
  return n == size && -1 == bad;
}

static bool write_pattern(const char *path, size_t size, uint64_t salt) {
  static uint8_t buf[32768];
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (-1 == fd) {
    CHECK_MSG(false, "create %s: %s (errno %d)", path, strerror(errno),
              errno);
    return false;
  }
  for (size_t off = 0; off < size; off += sizeof(buf)) {
    size_t n = size - off < sizeof(buf) ? size - off : sizeof(buf);
    pattern_fill(buf, n, salt, off);
    if (!write_all(fd, buf, n)) {
      CHECK_MSG(false, "write %s at %zu: %s (errno %d)", path, off,
                strerror(errno), errno);
      close(fd);
      return false;
    }
  }
  if (0 != close(fd)) {
    CHECK_MSG(false, "close %s: %s (errno %d)", path, strerror(errno), errno);
    return false;
  }
  return true;
}

#define CHURN_SLOTS 8

static int file_churn(void *arg) {
  struct worker *w = arg;
  uint64_t rng = w->seed;
  size_t sizes[CHURN_SLOTS] = {0};
  uint64_t salts[CHURN_SLOTS] = {0};
  bool live[CHURN_SLOTS] = {0};
  for (uint64_t it = 0; it < w->iterations && 0 == test_failures(); it++) {
    int slot = (int)(test_rand(&rng) % CHURN_SLOTS);
    char name[16], path[FS_PATH];
    snprintf(name, sizeof(name), "f%d", slot);
    path_join(path, sizeof(path), w->dir, name);
    if (live[slot] && 0 == test_rand(&rng) % 3) {
      if (!verify_file(path, sizes[slot], salts[slot])) {
        return 2;
      }
      if (0 != unlink(path)) {
        CHECK_MSG(false, "unlink %s: %s (errno %d)", path, strerror(errno),
                  errno);
        return 3;
      }
      live[slot] = false;
      continue;
    }
    sizes[slot] = 1 + test_rand(&rng) % 200000;
    salts[slot] = ((uint64_t)w->id << 32) | it;
    if (!write_pattern(path, sizes[slot], salts[slot]) ||
        !verify_file(path, sizes[slot], salts[slot])) {
      return 4;
    }
    live[slot] = true;
  }
  for (int slot = 0; slot < CHURN_SLOTS; slot++) {
    if (live[slot]) {
      char name[16], path[FS_PATH];
      snprintf(name, sizeof(name), "f%d", slot);
      path_join(path, sizeof(path), w->dir, name);
      verify_file(path, sizes[slot], salts[slot]);
    }
  }
  return 0;
}

static void churn_in_separate_dirs(const char *tag, int workers,
                                   uint64_t iterations, uint64_t timeout_ms) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), tag);
  struct worker w[WORKERS_MAX];
  for (int i = 0; i < workers; i++) {
    char name[8];
    snprintf(name, sizeof(name), "w%d", i);
    path_join(w[i].dir, sizeof(w[i].dir), dir, name);
    REQUIRE_POSIX(mkdir(w[i].dir, 0755));
    w[i].id = i;
    w[i].seed = test_seed() + (uint64_t)i * 0x1234567;
    w[i].iterations = iterations;
  }
  workers_run(file_churn, w, workers, timeout_ms);
  scratch_done(dir);
}

TEST_CASE(concurrent_writers_in_separate_dirs, 60000, 0) {
  churn_in_separate_dirs("churn", 4, test_scale(25), 50000);
}

TEST_CASE(heavy_file_churn, 60000, TEST_STRESS_ONLY) {
  churn_in_separate_dirs("hchurn", 6, test_scale(60), 900000);
}

#define FOLLOW_SIZE (4u << 20)
#define FOLLOW_CHUNK 8192

static int growing_writer(void *arg) {
  const char *path = arg;
  int fd = open(path, O_WRONLY);
  if (-1 == fd) {
    return 2;
  }
  static uint8_t buf[FOLLOW_CHUNK];
  for (size_t off = 0; off < FOLLOW_SIZE; off += sizeof(buf)) {
    pattern_fill(buf, sizeof(buf), 31, off);
    if (!write_all(fd, buf, sizeof(buf))) {
      return 3;
    }
  }
  close(fd);
  return 0;
}

TEST_CASE(reader_follows_a_growing_file, 60000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "follow");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "", 0));
  int fd = open(path, O_RDONLY);
  REQUIRE_POSIX(fd);
  int child = test_spawn(growing_writer, path);

  static uint8_t buf[65536];
  size_t total = 0;
  uint64_t t0 = test_now_ns();
  int empty_reads = 0;
  while (total < FOLLOW_SIZE) {
    ssize_t r = read(fd, buf, sizeof(buf));
    if (r < 0) {
      CHECK_MSG(false, "read at %zu: %s (errno %d)", total, strerror(errno),
                errno);
      break;
    }
    if (0 == r) {
      empty_reads++;
      if (elapsed_ms(t0) > 45000) {
        CHECK_MSG(false, "stuck at %zu bytes", total);
        break;
      }
      sleep_ms(1);
      continue;
    }
    long long bad = pattern_find_mismatch(buf, (size_t)r, 31, total);
    if (-1 != bad) {
      CHECK_MSG(false, "byte %llu wrong while the file grew",
                (unsigned long long)total + bad);
      break;
    }
    total += (size_t)r;
  }
  CHECK_EQ(total, FOLLOW_SIZE);
  test_note("caught up with the writer %d times", empty_reads);
  CHECK_EQ(test_wait(child, 30000), 0);
  close(fd);
  scratch_done(dir);
}

static int pipe_churn(void *arg) {
  struct worker *w = arg;
  uint64_t rng = w->seed;
  static uint8_t buf[60000], got[60000];
  for (uint64_t it = 0; it < w->iterations; it++) {
    int fd[2];
    if (0 != pipe(fd)) {
      CHECK_MSG(false, "pipe %llu: %s (errno %d)", (unsigned long long)it,
                strerror(errno), errno);
      return 2;
    }
    size_t n = 1 + test_rand(&rng) % sizeof(buf);
    pattern_fill(buf, n, it, 0);
    if (!write_all(fd[1], buf, n)) {
      CHECK_MSG(false, "write %zu: %s (errno %d)", n, strerror(errno), errno);
      return 3;
    }
    if (test_rand(&rng) & 1) {
      close(fd[1]);
      ssize_t r = read_full(fd[0], got, sizeof(got));
      CHECK_MSG(r == (ssize_t)n && 0 == memcmp(got, buf, n),
                "iteration %llu: read %ld of %zu", (unsigned long long)it,
                (long)r, n);
      close(fd[0]);
    } else {
      ssize_t r = read_full(fd[0], got, n);
      CHECK_MSG(r == (ssize_t)n && 0 == memcmp(got, buf, n),
                "iteration %llu: read %ld of %zu", (unsigned long long)it,
                (long)r, n);
      close(fd[0]);
      close(fd[1]);
    }
    if (test_failures()) {
      return 4;
    }
  }
  return 0;
}

TEST_CASE(pipe_churn, 30000, TEST_STRESS_ONLY) {
  struct worker w[4];
  for (int i = 0; i < 4; i++) {
    w[i].id = i;
    w[i].seed = test_seed() ^ (uint64_t)(i + 1) * 0x9e37;
    w[i].iterations = test_scale(40);
  }
  workers_run(pipe_churn, w, 4, 600000);
}

#define DIR_CHURN_LIVE 6

static int dir_churn(void *arg) {
  struct worker *w = arg;
  char base[FS_PATH];
  snprintf(base, sizeof(base), "%s", w->dir);
  uint64_t live_from = 0;
  for (uint64_t it = 0; it < w->iterations && 0 == test_failures(); it++) {
    char name[32], path[FS_PATH];
    snprintf(name, sizeof(name), "c%d-%llu", w->id, (unsigned long long)it);
    path_join(path, sizeof(path), base, name);
    bool as_dir = it & 1;
    if (as_dir ? 0 != mkdir(path, 0755) : !make_file(path, name, 4)) {
      CHECK_MSG(false, "create %s: %s (errno %d)", path, strerror(errno),
                errno);
      return 2;
    }
    if (it - live_from >= DIR_CHURN_LIVE) {
      snprintf(name, sizeof(name), "c%d-%llu", w->id,
               (unsigned long long)live_from);
      path_join(path, sizeof(path), base, name);
      if (!rm_tree(path)) {
        CHECK_MSG(false, "remove %s: %s (errno %d)", path, strerror(errno),
                  errno);
        return 3;
      }
      live_from++;
    }
    if (0 == it % 5) {
      size_t count = 0;
      char **names = list_dir(base, &count, NULL);
      if (!names) {
        CHECK_MSG(false, "opendir %s: %s (errno %d)", base, strerror(errno),
                  errno);
        return 4;
      }
      for (uint64_t k = live_from; k <= it; k++) {
        snprintf(name, sizeof(name), "c%d-%llu", w->id, (unsigned long long)k);
        int seen = 0;
        for (size_t i = 0; i < count; i++) {
          seen += 0 == strcmp(names[i], name);
        }
        CHECK_MSG(1 == seen, "%s listed %d times beside other churn", name,
                  seen);
      }
      free_list(names, count);
    }
  }
  for (uint64_t k = live_from; k < w->iterations; k++) {
    char name[32], path[FS_PATH];
    snprintf(name, sizeof(name), "c%d-%llu", w->id, (unsigned long long)k);
    path_join(path, sizeof(path), base, name);
    rm_tree(path);
  }
  return 0;
}

TEST_CASE(dir_churn_in_a_shared_dir, 30000, TEST_STRESS_ONLY) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "dchurn");
  struct worker w[4];
  for (int i = 0; i < 4; i++) {
    snprintf(w[i].dir, sizeof(w[i].dir), "%s", dir);
    w[i].id = i;
    w[i].seed = 0;
    w[i].iterations = test_scale(40);
  }
  workers_run(dir_churn, w, 4, 600000);
  scratch_done(dir);
}

#define PARALLEL_BIG (8u << 20)

static int big_file_cycle(void *arg) {
  struct worker *w = arg;
  char path[FS_PATH];
  path_join(path, sizeof(path), w->dir, "big");
  for (uint64_t it = 0; it < w->iterations; it++) {
    uint64_t salt = ((uint64_t)w->id << 40) | it;
    if (!write_pattern(path, PARALLEL_BIG, salt) ||
        !verify_file(path, PARALLEL_BIG, salt)) {
      return 2;
    }
    if (0 != unlink(path)) {
      CHECK_MSG(false, "unlink %s: %s (errno %d)", path, strerror(errno),
                errno);
      return 3;
    }
  }
  return 0;
}

TEST_CASE(big_files_in_parallel, 60000, TEST_STRESS_ONLY) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "bigpar");
  struct worker w[3];
  for (int i = 0; i < 3; i++) {
    char name[8];
    snprintf(name, sizeof(name), "w%d", i);
    path_join(w[i].dir, sizeof(w[i].dir), dir, name);
    REQUIRE_POSIX(mkdir(w[i].dir, 0755));
    w[i].id = i;
    w[i].iterations = test_scale(1);
  }
  workers_run(big_file_cycle, w, 3, 900000);
  scratch_done(dir);
}

#define STORM_FILES 5

static int open_storm(void *arg) {
  struct worker *w = arg;
  uint64_t rng = w->seed;
  for (uint64_t it = 0; it < w->iterations; it++) {
    int k = (int)(test_rand(&rng) % (STORM_FILES + 1));
    char name[16], path[FS_PATH];
    snprintf(name, sizeof(name), "s%d", k);
    path_join(path, sizeof(path), w->dir, name);
    errno = 0;
    int fd = open(path, O_RDONLY);
    if (STORM_FILES == k) {
      if (-1 != fd || ENOENT != errno) {
        CHECK_MSG(false, "open of a missing file: fd %d, errno %d", fd,
                  errno);
        return 2;
      }
      continue;
    }
    if (-1 == fd) {
      CHECK_MSG(false, "open %s: %s (errno %d)", path, strerror(errno),
                errno);
      return 3;
    }
    char buf[8] = {0};
    struct stat st;
    bool ok = 0 == fstat(fd, &st) && 2 == st.st_size &&
              2 == read(fd, buf, sizeof(buf)) && name[1] == buf[1];
    close(fd);
    if (!ok) {
      CHECK_MSG(false, "%s read back wrong", path);
      return 4;
    }
  }
  return 0;
}

TEST_CASE(open_storm_on_shared_files, 30000, TEST_STRESS_ONLY) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "storm");
  for (int k = 0; k < STORM_FILES; k++) {
    char name[16], path[FS_PATH];
    snprintf(name, sizeof(name), "s%d", k);
    path_join(path, sizeof(path), dir, name);
    REQUIRE(make_file(path, name, 2));
  }
  struct worker w[WORKERS_MAX];
  for (int i = 0; i < WORKERS_MAX; i++) {
    snprintf(w[i].dir, sizeof(w[i].dir), "%s", dir);
    w[i].id = i;
    w[i].seed = test_seed() + (uint64_t)i;
    w[i].iterations = test_scale(100);
  }
  workers_run(open_storm, w, WORKERS_MAX, 600000);
  scratch_done(dir);
}
