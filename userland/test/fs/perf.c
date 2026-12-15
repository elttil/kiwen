// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

#define SEQ_SIZE (8u << 20)
#define SEQ_CHUNK 32768

static int64_t kbps(uint64_t bytes, uint64_t ns) {
  return ns ? (int64_t)(bytes * 1000000000ull / ns / 1024) : 0;
}

TEST_CASE(metric_sequential_throughput, 60000, TEST_NO_STRESS) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "mseq");
  path_join(path, sizeof(path), dir, "f");
  static uint8_t buf[SEQ_CHUNK];

  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE_POSIX(fd);
  uint64_t t0 = test_now_ns();
  for (size_t off = 0; off < SEQ_SIZE; off += sizeof(buf)) {
    pattern_fill(buf, sizeof(buf), 41, off);
    if (!write_all(fd, buf, sizeof(buf))) {
      CHECK_MSG(false, "write at %zu: %s (errno %d)", off, strerror(errno),
                errno);
      break;
    }
  }
  uint64_t write_ns = test_now_ns() - t0;
  t0 = test_now_ns();
  CHECK_EQ(fsync(fd), 0);
  uint64_t sync_ns = test_now_ns() - t0;
  close(fd);

  fd = open(path, O_RDONLY);
  REQUIRE_POSIX(fd);
  size_t total = 0;
  t0 = test_now_ns();
  for (;;) {
    ssize_t r = read(fd, buf, sizeof(buf));
    if (r <= 0) {
      break;
    }
    total += (size_t)r;
  }
  uint64_t read_ns = test_now_ns() - t0;
  close(fd);
  CHECK_EQ(total, SEQ_SIZE);

  test_metric("seq_write_kbps", kbps(SEQ_SIZE, write_ns));
  test_metric("seq_fsync_ms", (int64_t)(sync_ns / 1000000));
  test_metric("seq_read_kbps", kbps(total, read_ns));
  scratch_done(dir);
}

#define SMALL_FILES 200

TEST_CASE(metric_small_file_cycle, 60000, TEST_NO_STRESS) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "msmall");
  static uint8_t payload[100];
  memset(payload, 'p', sizeof(payload));
  uint64_t create_ns = 0, write_ns = 0, close_ns = 0, unlink_ns = 0;
  uint64_t start = test_now_ns();
  for (int i = 0; i < SMALL_FILES; i++) {
    char name[16], path[FS_PATH];
    snprintf(name, sizeof(name), "s%d", i);
    path_join(path, sizeof(path), dir, name);
    uint64_t t = test_now_ns();
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    create_ns += test_now_ns() - t;
    if (-1 == fd) {
      CHECK_MSG(false, "create %d: %s (errno %d)", i, strerror(errno), errno);
      break;
    }
    t = test_now_ns();
    CHECK_EQ(write(fd, payload, sizeof(payload)), sizeof(payload));
    write_ns += test_now_ns() - t;
    t = test_now_ns();
    close(fd);
    close_ns += test_now_ns() - t;
    t = test_now_ns();
    CHECK_POSIX(unlink(path));
    unlink_ns += test_now_ns() - t;
  }
  uint64_t total_ns = test_now_ns() - start;
  test_metric("small_file_create_us",
              (int64_t)(create_ns / SMALL_FILES / 1000));
  test_metric("small_file_write_us", (int64_t)(write_ns / SMALL_FILES / 1000));
  test_metric("small_file_close_us", (int64_t)(close_ns / SMALL_FILES / 1000));
  test_metric("small_file_unlink_us",
              (int64_t)(unlink_ns / SMALL_FILES / 1000));
  test_metric("small_files_per_s", (int64_t)(SMALL_FILES * 1000000000ull /
                                             (total_ns ? total_ns : 1)));
  scratch_done(dir);
}

#define META_ENTRIES 300
#define META_STATS 300

TEST_CASE(metric_metadata_ops, 60000, TEST_NO_STRESS) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "mmeta");
  for (int i = 0; i < META_ENTRIES; i++) {
    char name[16];
    snprintf(name, sizeof(name), "e%d", i);
    path_join(path, sizeof(path), dir, name);
    REQUIRE(make_file(path, "", 0));
  }
  path_join(path, sizeof(path), dir, "e0");

  uint64_t t0 = test_now_ns();
  for (int i = 0; i < META_STATS; i++) {
    struct stat st;
    CHECK_POSIX(stat(path, &st));
  }
  uint64_t stat_ns = test_now_ns() - t0;

  t0 = test_now_ns();
  for (int i = 0; i < META_STATS; i++) {
    int fd = open(path, O_RDONLY);
    CHECK_POSIX(fd);
    close(fd);
  }
  uint64_t open_ns = test_now_ns() - t0;

  t0 = test_now_ns();
  DIR *d = opendir(dir);
  REQUIRE(d);
  int entries = 0;
  while (readdir(d)) {
    entries++;
  }
  closedir(d);
  uint64_t readdir_ns = test_now_ns() - t0;
  CHECK_GE(entries, META_ENTRIES);

  test_metric("stat_us", (int64_t)(stat_ns / META_STATS / 1000));
  test_metric("open_close_us", (int64_t)(open_ns / META_STATS / 1000));
  test_metric("readdir_us_per_entry",
              (int64_t)(readdir_ns / (entries ? entries : 1) / 1000));
  scratch_done(dir);
}

#define PIPE_SIZE (8u << 20)
#define PING_PONGS 200

static int pipe_sink(void *arg) {
  int *fd = arg;
  close(fd[1]);
  static uint8_t buf[65536];
  size_t total = 0;
  for (;;) {
    ssize_t r = read(fd[0], buf, sizeof(buf));
    if (r <= 0) {
      break;
    }
    total += (size_t)r;
  }
  return PIPE_SIZE == total ? 0 : 2;
}

static int pong(void *arg) {
  int *fds = arg;
  close(fds[1]);
  close(fds[2]);
  for (int i = 0; i < PING_PONGS; i++) {
    char c;
    if (1 != read(fds[0], &c, 1) || 1 != write(fds[3], &c, 1)) {
      return 2;
    }
  }
  return 0;
}

TEST_CASE(metric_pipe_throughput_and_latency, 60000, TEST_NO_STRESS) {
  int fd[2];
  REQUIRE_POSIX(pipe(fd));
  int child = test_spawn(pipe_sink, fd);
  close(fd[0]);
  static uint8_t buf[SEQ_CHUNK];
  memset(buf, 'q', sizeof(buf));
  uint64_t t0 = test_now_ns();
  for (size_t sent = 0; sent < PIPE_SIZE; sent += sizeof(buf)) {
    if (!write_all(fd[1], buf, sizeof(buf))) {
      CHECK_MSG(false, "write: %s (errno %d)", strerror(errno), errno);
      break;
    }
  }
  close(fd[1]);
  CHECK_EQ(test_wait(child, 30000), 0);
  uint64_t bulk_ns = test_now_ns() - t0;

  int ping[2], back[2];
  REQUIRE_POSIX(pipe(ping));
  REQUIRE_POSIX(pipe(back));
  int fds[4] = {ping[0], ping[1], back[0], back[1]};
  child = test_spawn(pong, fds);
  close(ping[0]);
  close(back[1]);
  t0 = test_now_ns();
  for (int i = 0; i < PING_PONGS; i++) {
    char c = 'p';
    if (1 != write(ping[1], &c, 1) || 1 != read(back[0], &c, 1)) {
      CHECK_MSG(false, "ping-pong %d failed: %s (errno %d)", i, strerror(errno),
                errno);
      break;
    }
  }
  uint64_t rtt_ns = (test_now_ns() - t0) / PING_PONGS;
  close(ping[1]);
  close(back[0]);
  CHECK_EQ(test_wait(child, 10000), 0);

  test_metric("pipe_kbps", kbps(PIPE_SIZE, bulk_ns));
  test_metric("pipe_roundtrip_us", (int64_t)(rtt_ns / 1000));
}

#define LS_SMALL 100
#define LS_LARGE 2000
#define LS_ROUNDS 5

static void ls_fill(const char *dir, int count) {
  for (int i = 0; i < count; i++) {
    char name[32], path[FS_PATH];
    snprintf(name, sizeof(name), "entry-%05d", i);
    path_join(path, sizeof(path), dir, name);
    REQUIRE(make_file(path, "", 0));
  }
}

// The fastest of LS_ROUNDS listings, in ns; with `stat_each`, ls -l.
static uint64_t ls_time(const char *dir, int count, bool stat_each) {
  uint64_t best = UINT64_MAX;
  for (int round = 0; round < LS_ROUNDS; round++) {
    uint64_t t0 = test_now_ns();
    DIR *d = opendir(dir);
    REQUIRE(d);
    int entries = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
      if (stat_each) {
        char path[FS_PATH];
        struct stat st;
        path_join(path, sizeof(path), dir, e->d_name);
        CHECK_POSIX(stat(path, &st));
      }
      entries++;
    }
    closedir(d);
    uint64_t ns = test_now_ns() - t0;
    CHECK_EQ(entries, count + 2);
    if (ns < best) {
      best = ns;
    }
  }
  return best;
}

TEST_CASE(metric_ls, 120000, TEST_NO_STRESS) {
  char small[FS_PATH], large[FS_PATH];
  scratch_make(small, sizeof(small), "mls1");
  scratch_make(large, sizeof(large), "mls2");
  ls_fill(small, LS_SMALL);
  ls_fill(large, LS_LARGE);

  uint64_t small_ns = ls_time(small, LS_SMALL, false);
  uint64_t large_ns = ls_time(large, LS_LARGE, false);
  uint64_t large_l_ns = ls_time(large, LS_LARGE, true);

  test_metric("ls_100_us", (int64_t)(small_ns / 1000));
  test_metric("ls_2000_us", (int64_t)(large_ns / 1000));
  test_metric("ls_100_ns_per_entry", (int64_t)(small_ns / (LS_SMALL + 2)));
  test_metric("ls_2000_ns_per_entry", (int64_t)(large_ns / (LS_LARGE + 2)));
  test_metric("ls_l_2000_us", (int64_t)(large_l_ns / 1000));
  scratch_done(small);
  scratch_done(large);
}

#define LINE_WRITES 1000

// One short line per write() against the same bytes in one write().
TEST_CASE(metric_line_writes_to_a_file, 60000, TEST_NO_STRESS) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "mline");
  path_join(path, sizeof(path), dir, "f");
  static const char line[] = "some_file_name\n";
  const size_t length = sizeof(line) - 1;
  static char all[LINE_WRITES * (sizeof(line) - 1)];
  for (size_t i = 0; i < LINE_WRITES; i++) {
    memcpy(all + i * length, line, length);
  }

  int fd = REQUIRE_POSIX(open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644));
  uint64_t t0 = test_now_ns();
  for (int i = 0; i < LINE_WRITES; i++) {
    CHECK_EQ(write(fd, line, length), (ssize_t)length);
  }
  uint64_t per_line_ns = (test_now_ns() - t0) / LINE_WRITES;
  close(fd);

  fd = REQUIRE_POSIX(open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644));
  t0 = test_now_ns();
  CHECK(write_all(fd, all, sizeof(all)));
  uint64_t one_write_ns = test_now_ns() - t0;
  close(fd);
  CHECK_EQ(file_size(path), (long long)sizeof(all));

  test_metric("line_write_ns", (int64_t)per_line_ns);
  test_metric("lines_in_one_write_us", (int64_t)(one_write_ns / 1000));
  scratch_done(dir);
}
