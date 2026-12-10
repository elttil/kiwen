// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Directory and metadata corners: big directories, odd names, error codes
// for paths through a file, timestamps, truncation across the indirection
// levels, a full disk.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

#define BLOCK 4096u

static int errno_of(int r) {
  return -1 == r ? errno : 0;
}

static void wide_name(char *out, int i) {
  memset(out, 'n', 120);
  snprintf(out, 120, "wide-%05d", i);
  out[strlen(out)] = '_';
  out[120] = '\0';
}

static int cmp_names(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

// Lists `dir` and checks it holds exactly wide_name(i) for each i with
// present[i].
static void check_wide_listing(const char *dir, const bool *present, int n) {
  size_t count = 0;
  int dots = 0;
  char **names = list_dir(dir, &count, &dots);
  REQUIRE(names);
  qsort(names, count, sizeof(*names), cmp_names);
  size_t at = 0;
  char want[128];
  for (int i = 0; i < n; i++) {
    if (!present[i]) {
      continue;
    }
    wide_name(want, i);
    if (at >= count || 0 != strcmp(names[at], want)) {
      CHECK_MSG(false, "entry %d: listing has \"%.20s\", want \"%.20s\"", i,
                at < count ? names[at] : "(end)", want);
      break;
    }
    at++;
  }
  CHECK_EQ(at, count);
  CHECK_EQ(dots, 2);
  free_list(names, count);
}

// 1000 entries of 128 bytes are 32 blocks: past the 12 direct pointers.
TEST_CASE(directory_spanning_indirect_blocks, 120000, 0) {
  enum { N = 1000 };
  char dir[FS_PATH], big[FS_PATH], name[128], path[FS_PATH];
  static bool present[N];
  scratch_make(dir, sizeof(dir), "bigdir");
  path_join(big, sizeof(big), dir, "d");
  REQUIRE_POSIX(mkdir(big, 0755));
  for (int i = 0; i < N; i++) {
    wide_name(name, i);
    path_join(path, sizeof(path), big, name);
    REQUIRE(make_file(path, name, 10));
    present[i] = true;
  }
  struct stat st;
  REQUIRE_POSIX(stat(big, &st));
  CHECK_GE(st.st_size, 13 * BLOCK);
  check_wide_listing(big, present, N);

  for (int i = 0; i < N; i += 2) {
    wide_name(name, i);
    path_join(path, sizeof(path), big, name);
    CHECK_POSIX(unlink(path));
    present[i] = false;
  }
  check_wide_listing(big, present, N);
  for (int i = 1; i < N; i += 2) {
    wide_name(name, i);
    path_join(path, sizeof(path), big, name);
    check_file(path, name, 10);
  }
  for (int i = 0; i < N; i += 4) {
    wide_name(name, i);
    path_join(path, sizeof(path), big, name);
    CHECK(make_file(path, name, 10));
    present[i] = true;
  }
  check_wide_listing(big, present, N);

  errno = 0;
  CHECK_EQ(rmdir(big), -1);
  CHECK(ENOTEMPTY == errno || EEXIST == errno);
  for (int i = 0; i < N; i++) {
    if (present[i]) {
      wide_name(name, i);
      path_join(path, sizeof(path), big, name);
      CHECK_POSIX(unlink(path));
    }
  }
  CHECK_POSIX(rmdir(big));
  scratch_done(dir);
}

TEST(odd_names_round_trip) {
  static const char *const names[] = {
      "...",     "..a",       ".hidden", "a b",  " lead", "trail ", "-dash",
      "~tilde",  "%s%n",      "a\\b",    "a\tb", "\xc3\xa4\xc3\xb6", "a.",
      "CON",     "#hash",     "a\"b'c",  "*",    "?",     "[x]",    "a;b|c&d",
      "\x01\x7f", "....",     "..  ",    "a\nb",
  };
  enum { N = sizeof(names) / sizeof(names[0]) };
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "odd");
  for (int i = 0; i < N; i++) {
    path_join(path, sizeof(path), dir, names[i]);
    CHECK_MSG(make_file(path, names[i], strlen(names[i])),
              "create \"%s\": %s (errno %d)", names[i], strerror(errno),
              errno);
  }
  size_t count = 0;
  int dots = 0;
  char **listed = list_dir(dir, &count, &dots);
  REQUIRE(listed);
  CHECK_EQ(count, N);
  for (int i = 0; i < N; i++) {
    int hits = 0;
    for (size_t j = 0; j < count; j++) {
      hits += 0 == strcmp(listed[j], names[i]);
    }
    CHECK_MSG(1 == hits, "\"%s\" listed %d times", names[i], hits);
    path_join(path, sizeof(path), dir, names[i]);
    check_file(path, names[i], strlen(names[i]));
  }
  free_list(listed, count);
  scratch_done(dir);
}

TEST(paths_through_a_file_are_enotdir) {
  char dir[FS_PATH], file[FS_PATH], under[FS_PATH], slash[FS_PATH],
      other[FS_PATH];
  scratch_make(dir, sizeof(dir), "notdir");
  path_join(file, sizeof(file), dir, "f");
  path_join(under, sizeof(under), file, "x");
  path_join(other, sizeof(other), dir, "other");
  snprintf(slash, sizeof(slash), "%s/", file);
  REQUIRE(make_file(file, "data", 4));
  struct stat st;

  CHECK_EQ(errno_of(mkdir(under, 0755)), ENOTDIR);
  CHECK_EQ(errno_of(unlink(under)), ENOTDIR);
  CHECK_EQ(errno_of(rmdir(under)), ENOTDIR);
  CHECK_EQ(errno_of(stat(under, &st)), ENOTDIR);
  CHECK_EQ(errno_of(rename(under, other)), ENOTDIR);
  CHECK_EQ(errno_of(rename(file, under)), ENOTDIR);
  CHECK_EQ(errno_of(open(under, O_RDONLY)), ENOTDIR);
  CHECK_EQ(errno_of(open(under, O_WRONLY | O_CREAT, 0644)), ENOTDIR);
  CHECK_EQ(errno_of(chdir(file)), ENOTDIR);

  CHECK_EQ(errno_of(stat(slash, &st)), ENOTDIR);
  CHECK_EQ(errno_of(open(slash, O_RDONLY)), ENOTDIR);
  CHECK_EQ(errno_of(unlink(slash)), ENOTDIR);
  check_file(file, "data", 4);
  scratch_done(dir);
}

TEST_CASE(stat_times_follow_the_file, 20000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "times");
  path_join(path, sizeof(path), dir, "f");
  time_t before = time(NULL);
  REQUIRE(make_file(path, "one", 3));
  struct stat created;
  REQUIRE_POSIX(stat(path, &created));
  CHECK_MSG(0 != created.st_mtime, "a new file's st_mtime is 0");
  CHECK_MSG(created.st_mtime >= before - 2 && created.st_mtime <= before + 60,
            "st_mtime %lld is not near time() %lld",
            (long long)created.st_mtime, (long long)before);

  sleep_ms(2100);
  int fd = open(path, O_WRONLY | O_APPEND);
  REQUIRE(-1 != fd);
  CHECK_EQ(write(fd, "two", 3), 3);
  close(fd);
  struct stat written;
  REQUIRE_POSIX(stat(path, &written));
  CHECK_MSG(written.st_mtime > created.st_mtime,
            "st_mtime %lld did not advance past %lld after a write 2s later",
            (long long)written.st_mtime, (long long)created.st_mtime);
  CHECK_MSG(0 != written.st_blocks, "st_blocks is 0 for a file holding data");
  scratch_done(dir);
}

static bool check_cut(int fd, uint64_t size, uint64_t cut, uint64_t salt) {
  static uint8_t buf[65536];
  if (0 != lseek(fd, 0, SEEK_SET)) {
    CHECK_MSG(false, "lseek: %s", strerror(errno));
    return false;
  }
  for (uint64_t off = 0; off < size;) {
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n <= 0) {
      CHECK_MSG(false, "cut %llu: read at %llu returned %zd of %llu",
                (unsigned long long)cut, (unsigned long long)off, n,
                (unsigned long long)size);
      return false;
    }
    for (ssize_t i = 0; i < n; i++) {
      uint64_t at = off + (uint64_t)i;
      uint8_t want = at < cut ? pattern_at(salt, at) : 0;
      if (buf[i] != want) {
        CHECK_MSG(false, "cut %llu: byte %llu is %02x, want %02x",
                  (unsigned long long)cut, (unsigned long long)at, buf[i],
                  want);
        return false;
      }
    }
    off += (uint64_t)n;
  }
  return true;
}

static bool fill_pattern(int fd, uint64_t size, uint64_t salt) {
  static uint8_t buf[65536];
  if (0 != lseek(fd, 0, SEEK_SET)) {
    return false;
  }
  for (uint64_t off = 0; off < size; off += sizeof(buf)) {
    size_t n = size - off < sizeof(buf) ? (size_t)(size - off) : sizeof(buf);
    pattern_fill(buf, n, salt, off);
    if (!write_all(fd, buf, n)) {
      return false;
    }
  }
  return true;
}

// The file reaches three blocks into the double-indirect range; each cut is
// taken from a full file and then grown back, so what was cut must read as
// zeroes and what was kept must be untouched.
TEST_CASE(truncate_at_every_indirection_boundary, 120000, 0) {
  const uint64_t direct_end = 12ull * BLOCK;
  const uint64_t single_end = direct_end + 1024ull * BLOCK;
  const uint64_t size = single_end + 3ull * BLOCK + 123;
  const uint64_t cuts[] = {
      0,
      1,
      BLOCK - 1,
      BLOCK,
      BLOCK + 1,
      direct_end - 1,
      direct_end,
      direct_end + 1,
      direct_end + BLOCK,
      direct_end + 500ull * BLOCK + 17,
      single_end - 1,
      single_end,
      single_end + 1,
      single_end + BLOCK,
      single_end + 2ull * BLOCK + 5,
      size - 1,
  };
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "cuts");
  path_join(path, sizeof(path), dir, "f");
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  REQUIRE(-1 != fd);
  for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
    uint64_t salt = 100 + i;
    REQUIRE(fill_pattern(fd, size, salt));
    REQUIRE_POSIX(ftruncate(fd, (off_t)cuts[i]));
    struct stat st;
    REQUIRE_POSIX(fstat(fd, &st));
    CHECK_EQ(st.st_size, cuts[i]);
    REQUIRE_POSIX(ftruncate(fd, (off_t)size));
    if (!check_cut(fd, size, cuts[i], salt)) {
      break;
    }
  }
  close(fd);
  scratch_done(dir);
}

TEST(position_after_truncate_and_foreign_growth) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "pos");
  path_join(path, sizeof(path), dir, "f");
  int a = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  int b = open(path, O_RDWR);
  REQUIRE(-1 != a && -1 != b);
  CHECK_EQ(write(a, "0123456789", 10), 10);
  CHECK_EQ(lseek(b, 0, SEEK_END), 10);
  CHECK_EQ(write(b, "abcdef", 6), 6);
  CHECK_EQ(lseek(a, 0, SEEK_END), 16);

  // A position left past the end reads EOF, and a write there leaves a hole.
  REQUIRE_POSIX(ftruncate(b, 4));
  char buf[32];
  CHECK_EQ(lseek(a, 0, SEEK_CUR), 16);
  CHECK_EQ(read(a, buf, sizeof(buf)), 0);
  CHECK_EQ(write(a, "Z", 1), 1);
  CHECK_EQ(pread(b, buf, sizeof(buf), 0), 17);
  CHECK_MEM_EQ(buf, "0123\0\0\0\0\0\0\0\0\0\0\0\0Z", 17);

  // O_APPEND finds the end wherever another descriptor moved it.
  int c = open(path, O_WRONLY | O_APPEND);
  REQUIRE(-1 != c);
  REQUIRE_POSIX(ftruncate(b, 2));
  CHECK_EQ(write(c, "xy", 2), 2);
  CHECK_EQ(pread(b, buf, sizeof(buf), 0), 4);
  CHECK_MEM_EQ(buf, "01xy", 4);
  CHECK_EQ(lseek(c, 0, SEEK_CUR), 4);

  errno = 0;
  int ro = open(path, O_RDONLY);
  REQUIRE(-1 != ro);
  CHECK_EQ(ftruncate(ro, 0), -1);
  CHECK(EBADF == errno || EINVAL == errno);
  CHECK_EQ(file_size(path), 4);
  CHECK_EQ(errno_of(ftruncate(a, -1)), EINVAL);
  close(a);
  close(b);
  close(c);
  close(ro);
  scratch_done(dir);
}

static long long nlink_at(const char *path) {
  struct stat st;
  return 0 == stat(path, &st) ? (long long)st.st_nlink : -1;
}

TEST(rename_over_open_and_over_directories) {
  char dir[FS_PATH], a[FS_PATH], b[FS_PATH], d1[FS_PATH], d2[FS_PATH],
      inner[FS_PATH], p1[FS_PATH], p2[FS_PATH];
  scratch_make(dir, sizeof(dir), "renopen");
  path_join(a, sizeof(a), dir, "a");
  path_join(b, sizeof(b), dir, "b");
  REQUIRE(make_file(a, "new-contents", 12));
  REQUIRE(make_file(b, "old", 3));
  int old = open(b, O_RDWR);
  REQUIRE(-1 != old);
  REQUIRE_POSIX(rename(a, b));
  char buf[32];
  CHECK_EQ(pread(old, buf, sizeof(buf), 0), 3);
  CHECK_MEM_EQ(buf, "old", 3);
  CHECK_EQ(pwrite(old, "OLD!", 4, 0), 4);
  check_file(b, "new-contents", 12);
  struct stat st;
  CHECK_POSIX(fstat(old, &st));
  CHECK_EQ(st.st_nlink, 0);
  close(old);
  check_file(b, "new-contents", 12);

  // A directory replaces an empty one in another parent; link counts follow.
  path_join(p1, sizeof(p1), dir, "p1");
  path_join(p2, sizeof(p2), dir, "p2");
  path_join(d1, sizeof(d1), p1, "d");
  path_join(d2, sizeof(d2), p2, "d");
  path_join(inner, sizeof(inner), d1, "inner");
  REQUIRE_POSIX(mkdir(p1, 0755));
  REQUIRE_POSIX(mkdir(p2, 0755));
  REQUIRE_POSIX(mkdir(d1, 0755));
  REQUIRE_POSIX(mkdir(d2, 0755));
  REQUIRE(make_file(inner, "in", 2));
  CHECK_EQ(nlink_at(p1), 3);
  CHECK_EQ(nlink_at(p2), 3);
  REQUIRE_POSIX(rename(d1, d2));
  CHECK_EQ(nlink_at(p1), 2);
  CHECK_EQ(nlink_at(p2), 3);
  CHECK_EQ(nlink_at(d2), 2);
  path_join(inner, sizeof(inner), d2, "inner");
  check_file(inner, "in", 2);

  char up[FS_PATH];
  snprintf(up, sizeof(up), "%s/d", p1);
  CHECK(!exists(up));

  CHECK_EQ(errno_of(rename(b, p2)), EISDIR);
  CHECK_EQ(errno_of(rename(p1, b)), ENOTDIR);
  errno = 0;
  CHECK_EQ(rename(p1, p2), -1);
  CHECK(ENOTEMPTY == errno || EEXIST == errno);
  path_join(inner, sizeof(inner), d2, "below");
  CHECK_EQ(errno_of(rename(p2, inner)), EINVAL);
  scratch_done(dir);
}

TEST(removed_directory_still_open) {
  char dir[FS_PATH], d[FS_PATH], f[FS_PATH], was[FS_PATH];
  scratch_make(dir, sizeof(dir), "gone");
  path_join(d, sizeof(d), dir, "d");
  REQUIRE_POSIX(mkdir(d, 0755));
  REQUIRE(getcwd(was, sizeof(was)));
  REQUIRE_POSIX(chdir(d));
  DIR *handle = opendir(d);
  REQUIRE(handle);
  REQUIRE_POSIX(rmdir(d));
  CHECK(!exists(d));

  // Nothing can be made in a directory that has no name.
  CHECK_EQ(errno_of(open("child", O_WRONLY | O_CREAT, 0644)), ENOENT);
  CHECK_EQ(errno_of(mkdir("sub", 0755)), ENOENT);
  int names = 0;
  struct dirent *e;
  while ((e = readdir(handle))) {
    names += 0 != strcmp(e->d_name, ".") && 0 != strcmp(e->d_name, "..");
  }
  CHECK_EQ(names, 0);
  closedir(handle);
  REQUIRE_POSIX(chdir(was));

  // The name is free again, for a file this time.
  path_join(f, sizeof(f), dir, "d");
  CHECK(make_file(f, "file", 4));
  check_file(f, "file", 4);
  scratch_done(dir);
}

// Slow: writes every free block. Named explicitly only.
TEST_CASE(disk_full_fails_cleanly_and_recovers, 2400000,
          TEST_EXPLICIT | TEST_SERIAL) {
  static uint8_t buf[65536];
  char dir[FS_PATH], keep[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "full");
  path_join(keep, sizeof(keep), dir, "keep");
  pattern_fill(buf, sizeof(buf), 9, 0);
  REQUIRE(make_file(keep, buf, sizeof(buf)));

  // Each file stops short of the largest a file may be.
  const uint64_t per_file = 1ull << 30;
  int files = 0;
  uint64_t total = 0;
  int full_errno = 0;
  uint64_t lap = test_now_ns();
  uint64_t noted = 0;
  for (; files < 16 && 0 == full_errno; files++) {
    snprintf(path, sizeof(path), "%s/fill-%d", dir, files);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (-1 == fd) {
      full_errno = errno;
      test_note("create of fill-%d failed: %s (errno %d)", files,
                strerror(errno), errno);
      break;
    }
    for (uint64_t off = 0; off < per_file;) {
      pattern_fill(buf, sizeof(buf), 1000 + files, off);
      ssize_t n = write(fd, buf, sizeof(buf));
      if (n <= 0) {
        full_errno = n < 0 ? errno : ENOSPC;
        break;
      }
      off += (uint64_t)n;
      total += (uint64_t)n;
      // The runner kills a binary that says nothing for two minutes.
      if (total - noted >= (256ull << 20)) {
        test_note("%llu MiB written, the last %llu at %llu KiB/s",
                  (unsigned long long)(total >> 20),
                  (unsigned long long)((total - noted) >> 20),
                  (unsigned long long)(((total - noted) >> 10) * 1000 /
                                       (elapsed_ms(lap) + 1)));
        noted = total;
        lap = test_now_ns();
      }
    }
    close(fd);
  }
  test_note("wrote %llu MiB in %d files before errno %d (%s)",
            (unsigned long long)(total >> 20), files, full_errno,
            strerror(full_errno));
  CHECK_EQ(full_errno, ENOSPC);

  // Full: every way of asking for one more block or inode says so.
  char more[FS_PATH];
  path_join(more, sizeof(more), dir, "more");
  int fd = open(more, O_WRONLY | O_CREAT, 0644);
  if (-1 != fd) {
    errno = 0;
    CHECK_EQ(write(fd, buf, sizeof(buf)), -1);
    CHECK_EQ(errno, ENOSPC);
    close(fd);
    CHECK_EQ(file_size(more), 0);
  } else {
    CHECK_EQ(errno, ENOSPC);
  }
  char sub[FS_PATH];
  path_join(sub, sizeof(sub), dir, "subdir");
  CHECK_EQ(errno_of(mkdir(sub, 0755)), ENOSPC);
  CHECK(!exists(sub));
  // Names long enough that the directory itself needs another block.
  int made = 0;
  int create_errno = 0;
  for (int i = 0; i < 200; i++) {
    char name[160];
    memset(name, 'q', sizeof(name));
    snprintf(name, sizeof(name), "long-%03d", i);
    name[strlen(name)] = '_';
    name[150] = '\0';
    path_join(path, sizeof(path), dir, name);
    int lf = open(path, O_WRONLY | O_CREAT, 0644);
    if (-1 == lf) {
      create_errno = errno;
      break;
    }
    close(lf);
    made++;
  }
  test_note("%d empty files made on the full disk, then errno %d", made,
            create_errno);
  CHECK(0 == create_errno || ENOSPC == create_errno);

  // Nothing that was there is damaged.
  size_t n = 0;
  uint8_t *data = slurp(keep, &n);
  REQUIRE(data);
  CHECK_EQ(n, sizeof(buf));
  CHECK(-1 == pattern_find_mismatch(data, n, 9, 0));
  free(data);
  size_t count = 0;
  int dots = 0;
  char **names = list_dir(dir, &count, &dots);
  REQUIRE(names);
  int listed_long = 0;
  for (size_t i = 0; i < count; i++) {
    listed_long += 0 == strncmp(names[i], "long-", 5);
  }
  CHECK_EQ(listed_long, made);
  free_list(names, count);

  // Space comes back.
  snprintf(path, sizeof(path), "%s/fill-0", dir);
  CHECK_POSIX(unlink(path));
  path_join(path, sizeof(path), dir, "after");
  pattern_fill(buf, sizeof(buf), 9, 0);
  CHECK(make_file(path, buf, sizeof(buf)));
  check_file(path, buf, sizeof(buf));
  CHECK_POSIX(mkdir(sub, 0755));
  scratch_done(dir);
}
