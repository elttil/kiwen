// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

// The test disk is made with 4 KiB blocks.
#define BLOCK 4096ull
#define PER_INDIRECT (BLOCK / 4)
#define SINGLE_START (12 * BLOCK)
#define DOUBLE_START ((12 + PER_INDIRECT) * BLOCK)
#define DOUBLE_END ((12 + PER_INDIRECT + PER_INDIRECT * PER_INDIRECT) * BLOCK)

static int open_ok(const char *path, int flags) {
  int fd = open(path, flags, 0644);
  if (-1 == fd) {
    test_check_fail(__FILE__, __LINE__, "open %s: %s (errno %d)", path,
                    strerror(errno), errno);
    test_abort();
  }
  return fd;
}

static bool make_pattern_file(const char *path, size_t n, uint64_t salt) {
  uint8_t *buf = malloc(n ? n : 1);
  if (!buf) {
    return false;
  }
  pattern_fill(buf, n, salt, 0);
  bool ok = make_file(path, buf, n);
  free(buf);
  return ok;
}

TEST(create_write_read) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "cwr");
  path_join(path, sizeof(path), dir, "f");
  int fd = open_ok(path, O_WRONLY | O_CREAT);
  CHECK_EQ(write(fd, "", 0), 0);
  const char msg[] = "hello, ext2";
  CHECK_EQ(write(fd, msg, sizeof(msg)), sizeof(msg));
  CHECK_POSIX(close(fd));
  CHECK_EQ(file_size(path), sizeof(msg));

  fd = open_ok(path, O_RDONLY);
  char buf[64] = {0};
  CHECK_EQ(read(fd, buf, sizeof(buf)), sizeof(msg));
  CHECK_STR_EQ(buf, msg);
  CHECK_EQ(read(fd, buf, sizeof(buf)), 0);
  CHECK_EQ(read(fd, buf, sizeof(buf)), 0);
  CHECK_EQ(read(fd, buf, 0), 0);
  close(fd);
  scratch_done(dir);
}

TEST(open_missing_is_enoent) {
  char dir[FS_PATH], path[FS_PATH], deep[FS_PATH];
  scratch_make(dir, sizeof(dir), "enoent");
  path_join(path, sizeof(path), dir, "missing");
  path_join(deep, sizeof(deep), dir, "nodir/f");

  errno = 0;
  CHECK_EQ(open(path, O_RDONLY), -1);
  CHECK_EQ(errno, ENOENT);
  errno = 0;
  CHECK_EQ(open(path, O_WRONLY), -1);
  CHECK_EQ(errno, ENOENT);
  CHECK(!exists(path));
  errno = 0;
  CHECK_EQ(open(deep, O_WRONLY | O_CREAT, 0644), -1);
  CHECK_EQ(errno, ENOENT);
  scratch_done(dir);
}

TEST(creat_excl_on_existing_is_eexist) {
  char dir[FS_PATH], path[FS_PATH], fresh[FS_PATH];
  scratch_make(dir, sizeof(dir), "excl");
  path_join(path, sizeof(path), dir, "f");
  path_join(fresh, sizeof(fresh), dir, "g");
  REQUIRE(make_file(path, "keep", 4));

  errno = 0;
  CHECK_EQ(open(path, O_WRONLY | O_CREAT | O_EXCL, 0644), -1);
  CHECK_EQ(errno, EEXIST);
  errno = 0;
  CHECK_EQ(open(dir, O_WRONLY | O_CREAT | O_EXCL, 0644), -1);
  CHECK_EQ(errno, EEXIST);
  check_file(path, "keep", 4);

  int fd = open(fresh, O_WRONLY | O_CREAT | O_EXCL, 0644);
  CHECK_POSIX(fd);
  if (-1 != fd) {
    close(fd);
  }
  CHECK_EQ(file_size(fresh), 0);
  scratch_done(dir);
}

TEST(trunc_on_open_empties_file) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "trunc");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_pattern_file(path, 100 * 1024, 1));

  int fd = open_ok(path, O_RDWR | O_TRUNC);
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, 0);
  char buf[8];
  CHECK_EQ(read(fd, buf, sizeof(buf)), 0);
  CHECK_EQ(write(fd, "abc", 3), 3);
  close(fd);
  check_file(path, "abc", 3);
  scratch_done(dir);
}

TEST(append_writes_land_at_end) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "append");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "0123456789", 10));

  int fd = open_ok(path, O_RDWR | O_APPEND);
  CHECK_EQ(write(fd, "AB", 2), 2);
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 12);
  CHECK_EQ(lseek(fd, 0, SEEK_SET), 0);
  CHECK_EQ(write(fd, "CD", 2), 2);
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 14);
  char buf[4] = {0};
  CHECK_EQ(pread(fd, buf, 3, 0), 3);
  CHECK_MEM_EQ(buf, "012", 3);
  close(fd);
  check_file(path, "0123456789ABCD", 14);
  scratch_done(dir);
}

#define APPEND_RECORD 64
#define APPEND_RECORDS 200

struct appender {
  const char *path;
  char letter;
};

static int append_records(void *arg) {
  struct appender *a = arg;
  int fd = open(a->path, O_WRONLY | O_APPEND);
  if (-1 == fd) {
    return 2;
  }
  uint8_t rec[APPEND_RECORD];
  memset(rec, a->letter, sizeof(rec));
  for (uint32_t seq = 0; seq < APPEND_RECORDS; seq++) {
    memcpy(rec + 1, &seq, sizeof(seq));
    if (sizeof(rec) != write(fd, rec, sizeof(rec))) {
      close(fd);
      return 3;
    }
  }
  close(fd);
  return 0;
}

TEST_CASE(append_from_two_processes_loses_nothing, 30000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "app2");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "", 0));

  struct appender a = {path, 'A'}, b = {path, 'B'};
  int pa = test_spawn(append_records, &a);
  int pb = test_spawn(append_records, &b);
  CHECK_EQ(test_wait(pa, 20000), 0);
  CHECK_EQ(test_wait(pb, 20000), 0);

  size_t n = 0;
  uint8_t *data = slurp(path, &n);
  REQUIRE(data);
  CHECK_EQ(n, 2 * APPEND_RECORDS * APPEND_RECORD);
  uint32_t next[2] = {0, 0};
  for (size_t off = 0; off + APPEND_RECORD <= n; off += APPEND_RECORD) {
    uint8_t *rec = data + off;
    if ('A' != rec[0] && 'B' != rec[0]) {
      CHECK_MSG(false, "record at %zu starts with %02x", off, rec[0]);
      break;
    }
    int w = rec[0] - 'A';
    uint32_t seq;
    memcpy(&seq, rec + 1, sizeof(seq));
    CHECK_MSG(seq == next[w], "writer %c: seq %u at %zu, expected %u", rec[0],
              seq, off, next[w]);
    next[w] = seq + 1;
    for (size_t i = 1 + sizeof(seq); i < APPEND_RECORD; i++) {
      if (rec[i] != rec[0]) {
        CHECK_MSG(false, "record at %zu torn at byte %zu", off, i);
        break;
      }
    }
  }
  free(data);
  scratch_done(dir);
}

TEST(lseek_whence_and_bad_offsets) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "lseek");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_pattern_file(path, 100, 7));
  int fd = open_ok(path, O_RDWR);
  uint8_t c = 0;

  CHECK_EQ(lseek(fd, 10, SEEK_SET), 10);
  CHECK_EQ(read(fd, &c, 1), 1);
  CHECK_EQ(c, pattern_at(7, 10));
  CHECK_EQ(lseek(fd, 5, SEEK_CUR), 16);
  CHECK_EQ(lseek(fd, -3, SEEK_CUR), 13);
  CHECK_EQ(lseek(fd, 0, SEEK_END), 100);
  CHECK_EQ(lseek(fd, -10, SEEK_END), 90);
  CHECK_EQ(read(fd, &c, 1), 1);
  CHECK_EQ(c, pattern_at(7, 90));

  errno = 0;
  CHECK_EQ(lseek(fd, 0, 99), (off_t)-1);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(lseek(fd, -1, SEEK_SET), (off_t)-1);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(lseek(fd, -200, SEEK_CUR), (off_t)-1);
  CHECK_EQ(errno, EINVAL);
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 91);
  close(fd);
  scratch_done(dir);
}

TEST(seek_past_eof_and_write_leaves_zero_hole) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "hole");
  path_join(path, sizeof(path), dir, "f");
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  const uint64_t far = 5 * BLOCK + 7;

  CHECK_EQ(write(fd, "head", 4), 4);
  CHECK_EQ(lseek(fd, 1 << 20, SEEK_SET), 1 << 20);
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, 4);
  char c;
  CHECK_EQ(read(fd, &c, 1), 0);

  CHECK_EQ(lseek(fd, 100, SEEK_SET), 100);
  CHECK_EQ(write(fd, "mid", 3), 3);
  CHECK_EQ(lseek(fd, far, SEEK_SET), far);
  CHECK_EQ(write(fd, "tail", 4), 4);
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, far + 4);
  close(fd);

  size_t n = 0;
  uint8_t *data = slurp(path, &n);
  REQUIRE(data);
  REQUIRE_EQ(n, far + 4);
  CHECK_MEM_EQ(data, "head", 4);
  CHECK_MEM_EQ(data + 100, "mid", 3);
  CHECK_MEM_EQ(data + far, "tail", 4);
  for (size_t i = 0; i < n; i++) {
    bool written = i < 4 || (i >= 100 && i < 103) || i >= far;
    if (!written && 0 != data[i]) {
      CHECK_MSG(false, "hole byte %zu is %02x", i, data[i]);
      break;
    }
  }
  free(data);
  scratch_done(dir);
}

TEST_CASE(sparse_writes_at_every_indirection_level, 30000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "sparse");
  path_join(path, sizeof(path), dir, "f");
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  const uint64_t offsets[] = {
      3,
      SINGLE_START + 5,
      DOUBLE_START + 9,
      DOUBLE_START + 77 * PER_INDIRECT * BLOCK + 1000,
      (1ull << 30) + 3,
      (3ull << 30) + 11,
  };
  const size_t n_offsets = sizeof(offsets) / sizeof(offsets[0]);
  uint8_t rec[16];
  for (size_t i = 0; i < n_offsets; i++) {
    pattern_fill(rec, sizeof(rec), i, 0);
    CHECK_EQ(pwrite(fd, rec, sizeof(rec), (off_t)offsets[i]), sizeof(rec));
  }
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, offsets[n_offsets - 1] + sizeof(rec));

  static uint8_t before[4096];
  for (size_t i = 0; i < n_offsets; i++) {
    uint8_t got[sizeof(rec)];
    CHECK_EQ(pread(fd, got, sizeof(got), (off_t)offsets[i]), sizeof(got));
    CHECK_MSG(-1 == pattern_find_mismatch(got, sizeof(got), i, 0),
              "record %zu at %llu read back wrong", i,
              (unsigned long long)offsets[i]);
    if (offsets[i] >= sizeof(before) + 16) {
      memset(before, 0xff, sizeof(before));
      off_t at = (off_t)(offsets[i] - sizeof(before));
      CHECK_EQ(pread(fd, before, sizeof(before), at), sizeof(before));
      for (size_t k = 0; k < sizeof(before); k++) {
        if (0 != before[k]) {
          CHECK_MSG(false, "hole before record %zu: byte %zu is %02x", i, k,
                    before[k]);
          break;
        }
      }
    }
  }
  close(fd);
  CHECK_POSIX(unlink(path));
  scratch_done(dir);
}

TEST(write_past_max_file_size_fails_cleanly) {
#ifndef __salsola__
  test_skip("the limit is ext2's with 4 KiB blocks");
#endif
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "maxsz");
  path_join(path, sizeof(path), dir, "f");
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  CHECK_EQ(write(fd, "x", 1), 1);
  errno = 0;
  CHECK_EQ(pwrite(fd, "y", 1, (off_t)DOUBLE_END + BLOCK), -1);
  CHECK_EQ(errno, EFBIG);
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, 1);
  close(fd);
  scratch_done(dir);
}

TEST(pread_pwrite_leave_offset_alone) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "pread");
  path_join(path, sizeof(path), dir, "f");
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  uint8_t buf[4096];
  pattern_fill(buf, sizeof(buf), 3, 0);
  CHECK_EQ(write(fd, buf, sizeof(buf)), sizeof(buf));
  CHECK_EQ(lseek(fd, 100, SEEK_SET), 100);

  CHECK_EQ(pwrite(fd, "XYZ", 3, 2000), 3);
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 100);
  char got[4] = {0};
  CHECK_EQ(pread(fd, got, 3, 2000), 3);
  CHECK_MEM_EQ(got, "XYZ", 3);
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 100);
  CHECK_EQ(pread(fd, got, 3, 4096), 0);
  CHECK_EQ(pread(fd, got, 3, 9000), 0);
  CHECK_EQ(pread(fd, got, 3, 4094), 2);

  uint8_t c;
  CHECK_EQ(read(fd, &c, 1), 1);
  CHECK_EQ(c, buf[100]);
  CHECK_EQ(pwrite(fd, "end", 3, 10000), 3);
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 101);
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, 10003);
  close(fd);
  scratch_done(dir);
}

static void write_and_verify_size(const char *path, size_t size) {
  static uint8_t buf[32768];
  int fd = open_ok(path, O_WRONLY | O_CREAT | O_TRUNC);
  for (size_t off = 0; off < size; off += sizeof(buf)) {
    size_t n = size - off < sizeof(buf) ? size - off : sizeof(buf);
    pattern_fill(buf, n, size, off);
    if (!write_all(fd, buf, n)) {
      CHECK_MSG(false, "size %zu: write at %zu failed: %s (errno %d)", size,
                off, strerror(errno), errno);
      close(fd);
      return;
    }
  }
  CHECK_POSIX(close(fd));
  CHECK_MSG(file_size(path) == (long long)size, "size %zu: stat says %lld",
            size, file_size(path));

  fd = open_ok(path, O_RDONLY);
  size_t off = 0;
  for (;;) {
    ssize_t r = read(fd, buf, sizeof(buf));
    if (r <= 0) {
      CHECK_MSG(0 == r, "size %zu: read at %zu failed: %s (errno %d)", size,
                off, strerror(errno), errno);
      break;
    }
    long long bad = pattern_find_mismatch(buf, (size_t)r, size, off);
    if (-1 != bad) {
      CHECK_MSG(false, "size %zu: byte %llu wrong", size,
                (unsigned long long)off + bad);
      break;
    }
    off += (size_t)r;
  }
  CHECK_MSG(off == size, "size %zu: read back %zu bytes", size, off);
  close(fd);
}

TEST_CASE(sizes_at_block_and_indirection_boundaries, 60000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "bound");
  path_join(path, sizeof(path), dir, "f");
  const size_t sizes[] = {
      0,
      1,
      BLOCK - 1,
      BLOCK,
      BLOCK + 1,
      SINGLE_START - 1,
      SINGLE_START,
      SINGLE_START + 1,
      DOUBLE_START - 1,
      DOUBLE_START,
      DOUBLE_START + 1,
      7,
  };
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    write_and_verify_size(path, sizes[i]);
  }
  scratch_done(dir);
}

TEST(large_io_calls_are_not_short) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "short");
  path_join(path, sizeof(path), dir, "f");
  static uint8_t buf[100000];
  pattern_fill(buf, sizeof(buf), 13, 0);
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  CHECK_EQ(write(fd, buf, sizeof(buf)), sizeof(buf));
  CHECK_EQ(pwrite(fd, buf, sizeof(buf), sizeof(buf)), sizeof(buf));
  CHECK_EQ(lseek(fd, 0, SEEK_SET), 0);
  CHECK_EQ(read(fd, buf, sizeof(buf)), sizeof(buf));
  CHECK_EQ(pread(fd, buf, sizeof(buf), sizeof(buf)), sizeof(buf));
  close(fd);
  scratch_done(dir);
}

static ssize_t pread_full(int fd, uint8_t *buf, size_t n, size_t at) {
  size_t got = 0;
  while (got < n) {
    ssize_t r = pread(fd, buf + got, n - got, (off_t)(at + got));
    if (r <= 0) {
      return got ? (ssize_t)got : r;
    }
    got += (size_t)r;
  }
  return (ssize_t)got;
}

#define BIG_FILE (16u << 20)

TEST_CASE(large_file_pattern_verified, 120000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "big");
  path_join(path, sizeof(path), dir, "f");
  uint64_t rng = test_seed();
  const uint64_t salt = 0xb16;
  static uint8_t buf[100000];

  int fd = open_ok(path, O_WRONLY | O_CREAT | O_TRUNC);
  size_t off = 0;
  while (off < BIG_FILE) {
    size_t n = 1 + test_rand(&rng) % sizeof(buf);
    if (n > BIG_FILE - off) {
      n = BIG_FILE - off;
    }
    pattern_fill(buf, n, salt, off);
    if (!write_all(fd, buf, n)) {
      CHECK_MSG(false, "write of %zu at %zu: %s (errno %d)", n, off,
                strerror(errno), errno);
      break;
    }
    off += n;
  }
  CHECK_POSIX(close(fd));
  CHECK_EQ(file_size(path), BIG_FILE);

  fd = open_ok(path, O_RDONLY);
  off = 0;
  for (;;) {
    size_t n = 1 + test_rand(&rng) % sizeof(buf);
    ssize_t r = read(fd, buf, n);
    if (r <= 0) {
      CHECK_MSG(0 == r, "read at %zu: %s (errno %d)", off, strerror(errno),
                errno);
      break;
    }
    long long bad = pattern_find_mismatch(buf, (size_t)r, salt, off);
    if (-1 != bad) {
      CHECK_MSG(false, "byte %llu wrong", (unsigned long long)off + bad);
      break;
    }
    off += (size_t)r;
  }
  CHECK_EQ(off, BIG_FILE);

  for (int i = 0; i < 64; i++) {
    size_t at = test_rand(&rng) % BIG_FILE;
    size_t n = 1 + test_rand(&rng) % 70000;
    size_t want = n < BIG_FILE - at ? n : BIG_FILE - at;
    ssize_t r = pread_full(fd, buf, n, at);
    CHECK_MSG(r == (ssize_t)want, "pread %zu at %zu gave %ld", n, at,
              (long)r);
    if (r > 0 && -1 != pattern_find_mismatch(buf, (size_t)r, salt, at)) {
      CHECK_MSG(false, "pread %zu at %zu returned wrong bytes", n, at);
    }
  }
  close(fd);
  scratch_done(dir);
}

#define SHADOW_CAP (300 * 1024)
#define SHADOW_OP_MAX 5000

TEST_CASE(random_io_matches_shadow, 60000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "shadow");
  path_join(path, sizeof(path), dir, "f");
  uint64_t rng = test_seed();
  uint8_t *shadow = calloc(1, SHADOW_CAP);
  uint8_t *buf = malloc(SHADOW_OP_MAX);
  REQUIRE(shadow && buf);
  size_t size = 0;
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);

  uint64_t ops = test_scale(400);
  for (uint64_t op = 0; op < ops && 0 == test_failures(); op++) {
    size_t len = 1 + test_rand(&rng) % SHADOW_OP_MAX;
    size_t at = test_rand(&rng) % (SHADOW_CAP - len);
    switch (test_rand(&rng) % 4) {
    case 0:
    case 1: {
      for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)test_rand(&rng);
      }
      ssize_t w;
      if (test_rand(&rng) & 1) {
        w = pwrite(fd, buf, len, (off_t)at);
      } else {
        CHECK_EQ(lseek(fd, (off_t)at, SEEK_SET), at);
        w = write(fd, buf, len);
      }
      CHECK_MSG(w == (ssize_t)len, "op %llu: write %zu at %zu gave %ld",
                (unsigned long long)op, len, at, (long)w);
      memcpy(shadow + at, buf, len);
      if (at + len > size) {
        size = at + len;
      }
      break;
    }
    case 2: {
      ssize_t r = pread(fd, buf, len, (off_t)at);
      size_t want = at >= size ? 0 : (size - at < len ? size - at : len);
      CHECK_MSG(r == (ssize_t)want, "op %llu: pread %zu at %zu gave %ld, want %zu",
                (unsigned long long)op, len, at, (long)r, want);
      if (r > 0 && 0 != memcmp(buf, shadow + at, (size_t)r)) {
        CHECK_MSG(false, "op %llu: pread %zu at %zu differs from shadow",
                  (unsigned long long)op, len, at);
      }
      break;
    }
    case 3: {
      if (size + len > SHADOW_CAP) {
        break;
      }
      for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)test_rand(&rng);
      }
      CHECK_EQ(lseek(fd, 0, SEEK_END), size);
      CHECK_EQ(write(fd, buf, len), len);
      memcpy(shadow + size, buf, len);
      size += len;
      break;
    }
    }
  }
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, size);
  close(fd);
  check_file(path, shadow, size);
  free(shadow);
  free(buf);
  scratch_done(dir);
}

TEST(two_fds_see_each_others_writes) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "twofd");
  path_join(path, sizeof(path), dir, "f");
  int a = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  int b = open_ok(path, O_RDONLY);
  char buf[16] = {0};

  CHECK_EQ(write(a, "first", 5), 5);
  CHECK_EQ(read(b, buf, sizeof(buf)), 5);
  CHECK_MEM_EQ(buf, "first", 5);
  CHECK_EQ(pwrite(a, "XY", 2, 1), 2);
  CHECK_EQ(pread(b, buf, 5, 0), 5);
  CHECK_MEM_EQ(buf, "fXYst", 5);

  struct stat sa, sb;
  CHECK_POSIX(fstat(a, &sa));
  CHECK_POSIX(fstat(b, &sb));
  CHECK_EQ(sa.st_ino, sb.st_ino);
  CHECK_EQ(sb.st_size, 5);

  int c = open_ok(path, O_WRONLY | O_TRUNC);
  CHECK_POSIX(fstat(b, &sb));
  CHECK_EQ(sb.st_size, 0);
  CHECK_EQ(read(b, buf, sizeof(buf)), 0);
  close(a);
  close(b);
  close(c);
  scratch_done(dir);
}

static int read_ten(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[10];
  return 10 == read(fd, buf, sizeof(buf)) ? 0 : 1;
}

TEST(dup_and_fork_share_the_offset) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "dup");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_pattern_file(path, 100, 9));
  int fd = open_ok(path, O_RDONLY);
  int d = dup(fd);
  REQUIRE_POSIX(d);

  uint8_t buf[10];
  CHECK_EQ(read(fd, buf, 10), 10);
  CHECK_EQ(read(d, buf, 10), 10);
  CHECK_MSG(-1 == pattern_find_mismatch(buf, 10, 9, 10),
            "read through the dup did not continue at offset 10");
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 20);

  CHECK_EQ(lseek(fd, 30, SEEK_SET), 30);
  CHECK_EQ(test_wait(test_spawn(read_ten, &fd), 5000), 0);
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 40);
  close(d);
  close(fd);
  scratch_done(dir);
}

TEST(queued_reads_at_the_position_do_not_overlap) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "queued");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_pattern_file(path, 100, 11));
  int fd = open_ok(path, O_RDONLY);

  u64 first, second;
  REQUIRE_POSIX(read_async(fd, 10, &first));
  REQUIRE_POSIX(read_async(fd, 10, &second));
  uint8_t buf[10];
  CHECK_EQ(read_result(second, buf, sizeof(buf)), 10);
  CHECK_MSG(-1 == pattern_find_mismatch(buf, 10, 11, 10),
            "the second queued read did not start at offset 10");
  CHECK_EQ(read_result(first, buf, sizeof(buf)), 10);
  CHECK_MSG(-1 == pattern_find_mismatch(buf, 10, 11, 0),
            "the first queued read did not start at offset 0");
  CHECK_EQ(lseek(fd, 0, SEEK_CUR), 20);

  // A request behind an abandoned read still gets its turn.
  u64 abandoned;
  REQUIRE_POSIX(read_async(fd, 10, &abandoned));
  async_fs_cancel(abandoned);
  CHECK_EQ(lseek(fd, 50, SEEK_SET), 50);
  CHECK_EQ(read(fd, buf, sizeof(buf)), 10);
  CHECK_MSG(-1 == pattern_find_mismatch(buf, 10, 11, 50),
            "the read after a seek did not start at offset 50");
  close(fd);
  scratch_done(dir);
}

#define MANY_FDS 100

TEST_CASE(many_open_fds_keep_their_offsets, 30000, 0) {
  char dir[FS_PATH];
  scratch_make(dir, sizeof(dir), "manyfd");
  static int fds[MANY_FDS];
  for (int i = 0; i < MANY_FDS; i++) {
    char path[FS_PATH], name[16];
    snprintf(name, sizeof(name), "f%03d", i);
    path_join(path, sizeof(path), dir, name);
    fds[i] = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  }
  for (int round = 0; round < 2; round++) {
    for (int i = 0; i < MANY_FDS; i++) {
      char rec[8];
      snprintf(rec, sizeof(rec), "%c%03d", 'a' + round, i);
      CHECK_EQ(write(fds[i], rec, 4), 4);
    }
  }
  int bad = 0;
  for (int i = 0; i < MANY_FDS; i++) {
    char want[16], got[16] = {0};
    snprintf(want, sizeof(want), "a%03db%03d", i, i);
    if (8 != pread(fds[i], got, 8, 0) || 0 != memcmp(got, want, 8)) {
      if (0 == bad++) {
        CHECK_MSG(false, "file %d holds \"%.8s\", want \"%s\"", i, got, want);
      }
    }
    close(fds[i]);
  }
  CHECK_MSG(0 == bad, "%d of %d files lost their first write", bad, MANY_FDS);
  scratch_done(dir);
}

TEST(unlink_while_open_keeps_data) {
  char dir[FS_PATH], path[FS_PATH], other[FS_PATH];
  scratch_make(dir, sizeof(dir), "unlnk");
  path_join(path, sizeof(path), dir, "f");
  path_join(other, sizeof(other), dir, "g");
  REQUIRE(make_pattern_file(path, 10000, 4));
  int fd = open_ok(path, O_RDONLY);

  CHECK_POSIX(unlink(path));
  CHECK(!exists(path));
  errno = 0;
  CHECK_EQ(open(path, O_RDONLY), -1);
  CHECK_EQ(errno, ENOENT);

  static uint8_t buf[10000];
  ssize_t n = read_full(fd, buf, sizeof(buf));
  CHECK_EQ(n, sizeof(buf));
  CHECK_MSG(n <= 0 || -1 == pattern_find_mismatch(buf, (size_t)n, 4, 0),
            "an unlinked file's data changed under its open fd");
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  CHECK_EQ(st.st_size, sizeof(buf));

  REQUIRE(make_file(other, "intruder", 8));
  char peek[8] = {0};
  CHECK_EQ(pread(fd, peek, sizeof(peek), 0), sizeof(peek));
  CHECK_MSG(0 != memcmp(peek, "intruder", 8),
            "the fd of an unlinked file reads a file created after it");
  close(fd);
  scratch_done(dir);
}

TEST(unlink_while_open_then_write) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "unlnkw");
  path_join(path, sizeof(path), dir, "f");
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  static uint8_t buf[3 * 4096];
  pattern_fill(buf, sizeof(buf), 5, 0);
  CHECK_EQ(write(fd, buf, 100), 100);
  CHECK_POSIX(unlink(path));
  CHECK_EQ(write(fd, buf + 100, sizeof(buf) - 100), sizeof(buf) - 100);
  static uint8_t got[sizeof(buf)];
  CHECK_EQ(pread(fd, got, sizeof(got), 0), sizeof(got));
  CHECK_MEM_EQ(got, buf, sizeof(buf));
  close(fd);
  scratch_done(dir);
}

TEST(stat_fstat_access_report_types_and_sizes) {
  char dir[FS_PATH], path[FS_PATH], missing[FS_PATH];
  scratch_make(dir, sizeof(dir), "stat");
  path_join(path, sizeof(path), dir, "f");
  path_join(missing, sizeof(missing), dir, "missing");
  REQUIRE(make_file(path, "12345", 5));

  struct stat st, fst;
  CHECK_POSIX(stat(path, &st));
  CHECK(S_ISREG(st.st_mode));
  CHECK_EQ(st.st_size, 5);
  CHECK_EQ(st.st_nlink, 1);
  CHECK_POSIX(stat(dir, &st));
  CHECK(S_ISDIR(st.st_mode));
  CHECK_EQ(st.st_nlink, 2);
  CHECK_POSIX(stat("/", &st));
  CHECK(S_ISDIR(st.st_mode));

  int fd = open_ok(path, O_RDWR);
  CHECK_POSIX(stat(path, &st));
  CHECK_POSIX(fstat(fd, &fst));
  CHECK_EQ(st.st_ino, fst.st_ino);
  CHECK_EQ(lseek(fd, 0, SEEK_END), 5);
  CHECK_EQ(write(fd, "678", 3), 3);
  CHECK_POSIX(fstat(fd, &fst));
  CHECK_EQ(fst.st_size, 8);
  close(fd);

  errno = 0;
  CHECK_EQ(stat(missing, &st), -1);
  CHECK_EQ(errno, ENOENT);
  CHECK_EQ(access(path, F_OK), 0);
  CHECK_EQ(access(path, R_OK | W_OK), 0);
  CHECK_EQ(access(dir, F_OK), 0);
  errno = 0;
  CHECK_EQ(access(missing, F_OK), -1);
  CHECK_EQ(errno, ENOENT);
  scratch_done(dir);
}

struct trunc_args {
  int fd;
  off_t length;
};

static int do_ftruncate(void *arg) {
  struct trunc_args *a = arg;
  return errno_code(ftruncate(a->fd, a->length));
}

TEST(ftruncate_works_or_fails_cleanly) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "ftrunc");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_pattern_file(path, 10000, 6));
  int fd = open_ok(path, O_RDWR);

  struct trunc_args shrink = {fd, 100};
  int code = isolated(do_ftruncate, &shrink, 5000);
  CHECK_MSG(FN_ABORTED != code && FN_TIMEOUT != code,
            "ftruncate() took its process down instead of returning");
  struct stat st;
  CHECK_POSIX(fstat(fd, &st));
  if (0 == code) {
    CHECK_EQ(st.st_size, 100);
    struct trunc_args grow = {fd, 5000};
    CHECK_EQ(isolated(do_ftruncate, &grow, 5000), 0);
    size_t n = 0;
    uint8_t *data = slurp(path, &n);
    REQUIRE(data);
    CHECK_EQ(n, 5000);
    CHECK(-1 == pattern_find_mismatch(data, 100, 6, 0));
    for (size_t i = 100; i < n; i++) {
      if (data[i]) {
        CHECK_MSG(false, "grown byte %zu is %02x", i, data[i]);
        break;
      }
    }
    free(data);
  } else if (code >= 100) {
    test_note("ftruncate unsupported: %s (errno %d)",
              strerror(code_errno(code)), code_errno(code));
    CHECK_EQ(st.st_size, 10000);
  }
  close(fd);
  scratch_done(dir);
}

TEST(fsync_sync_and_closed_od_errors) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "fsync");
  path_join(path, sizeof(path), dir, "f");
  int fd = open_ok(path, O_RDWR | O_CREAT | O_TRUNC);
  CHECK_EQ(write(fd, "data", 4), 4);
  CHECK_EQ(fsync(fd), 0);
  int dfd = open_ok(dir, O_RDONLY);
  CHECK_EQ(fsync(dfd), 0);
  sync();
  close(dfd);
  CHECK_POSIX(close(fd));

  char c;
  struct stat st;
  errno = 0;
  CHECK_EQ(fsync(fd), -1);
  CHECK_EQ(errno, EBADF);
  errno = 0;
  CHECK_EQ(read(fd, &c, 1), -1);
  CHECK_EQ(errno, EBADF);
  errno = 0;
  CHECK_EQ(write(fd, "x", 1), -1);
  CHECK_EQ(errno, EBADF);
  errno = 0;
  CHECK_EQ(fstat(fd, &st), -1);
  CHECK_EQ(errno, EBADF);
  errno = 0;
  CHECK_EQ(close(fd), -1);
  CHECK_EQ(errno, EBADF);
  check_file(path, "data", 4);
  scratch_done(dir);
}

TEST(access_mode_of_an_fd_is_enforced) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "mode");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "orig", 4));

  int r = open_ok(path, O_RDONLY);
  errno = 0;
  CHECK_EQ(write(r, "XXXX", 4), -1);
  CHECK_MSG(EBADF == errno || EPERM == errno, "write on O_RDONLY: errno %d",
            errno);
  errno = 0;
  CHECK_EQ(pwrite(r, "XXXX", 4, 0), -1);
  close(r);

  int w = open_ok(path, O_WRONLY);
  char buf[4];
  errno = 0;
  CHECK_EQ(read(w, buf, sizeof(buf)), -1);
  CHECK_MSG(EBADF == errno || EPERM == errno, "read on O_WRONLY: errno %d",
            errno);
  close(w);
  check_file(path, "orig", 4);
  scratch_done(dir);
}

TEST(directory_cannot_be_opened_for_writing) {
  char dir[FS_PATH], sub[FS_PATH], inner[FS_PATH];
  scratch_make(dir, sizeof(dir), "wrdir");
  path_join(sub, sizeof(sub), dir, "sub");
  path_join(inner, sizeof(inner), sub, "keep");
  REQUIRE_POSIX(mkdir(sub, 0755));
  REQUIRE(make_file(inner, "k", 1));

  // A writable directory connection is a scope here, so the
  // open may succeed; writing its entries through it may not.
  const int flags[] = {O_WRONLY, O_RDWR, O_WRONLY | O_CREAT};
  for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
    errno = 0;
    int fd = open(sub, flags[i], 0644);
    if (-1 == fd) {
      CHECK_EQ(errno, EISDIR);
      continue;
    }
    errno = 0;
    CHECK_EQ(write(fd, "XXXXXXXX", 8), -1);
    CHECK_EQ(errno, EISDIR);
    close(fd);
  }
  errno = 0;
  int fd = open(sub, O_WRONLY | O_TRUNC);
  CHECK_EQ(fd, -1);
  CHECK_EQ(errno, EISDIR);
  if (-1 != fd) {
    close(fd);
  }

  char made[FS_PATH];
  path_join(made, sizeof(made), dir, "new/");
  errno = 0;
  fd = open(made, O_WRONLY | O_CREAT, 0644);
  CHECK_EQ(fd, -1);
  CHECK_EQ(errno, EISDIR);
  if (-1 != fd) {
    close(fd);
  }
  CHECK(exists(inner));
  CHECK_EQ(file_size(inner), 1);
  scratch_done(dir);
}
