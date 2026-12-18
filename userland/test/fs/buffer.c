// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <fs_buffer.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

#define BUFFER_BYTES (512u << 10)
#define FILE_BYTES (300u << 10)

static u8 *buffer_new(int *out_shm) {
  void *mapped = NULL;
  REQUIRE_OK(sa_shm_create(BUFFER_BYTES, out_shm));
  REQUIRE_OK(sa_mmap(NULL, BUFFER_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
                     *out_shm, 0, &mapped));
  return mapped;
}

static err_t read_buf(int fd, u64 buffer, size_t at, size_t count,
                      size_t offset, size_t *out_n) {
  int reply_od;
  err_t e = fs_read_buf_async(fd, buffer, at, count, offset, &reply_od);
  return (ERROR_SUCCESS != e) ? e : fs_buf_result(reply_od, out_n);
}

static err_t write_buf(int fd, u64 buffer, size_t at, size_t count,
                       size_t offset, size_t *out_n) {
  int reply_od;
  err_t e = fs_write_buf_async(fd, buffer, at, count, offset, &reply_od);
  return (ERROR_SUCCESS != e) ? e : fs_buf_result(reply_od, out_n);
}

TEST(buffer_read_matches_file) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "bufr");
  path_join(path, sizeof(path), dir, "f");
  uint8_t *want = malloc(FILE_BYTES);
  REQUIRE(want);
  pattern_fill(want, FILE_BYTES, 7, 0);
  REQUIRE(make_file(path, want, FILE_BYTES));
  free(want);

  int shm;
  u8 *mem = buffer_new(&shm);
  int fd = open(path, O_RDONLY);
  REQUIRE_POSIX(fd);
  u64 buffer;
  REQUIRE_OK(fs_attach_once(fd, shm, BUFFER_BYTES, &buffer));

  size_t total = 0;
  while (total < FILE_BYTES) {
    size_t n = 0;
    REQUIRE_OK(read_buf(fd, buffer, total, BUFFER_BYTES - total, total, &n));
    if (0 == n) {
      break;
    }
    total += n;
  }
  CHECK_EQ(total, FILE_BYTES);
  CHECK_EQ(pattern_find_mismatch(mem, FILE_BYTES, 7, 0), -1);

  // Unaligned on both sides, and past what the first loop wrote.
  size_t n = 0;
  CHECK_OK(read_buf(fd, buffer, 400001, 5000, 777, &n));
  CHECK_EQ(n, 5000);
  CHECK_EQ(pattern_find_mismatch(mem + 400001, 5000, 7, 777), -1);

  CHECK_OK(read_buf(fd, buffer, 0, 100, FILE_BYTES, &n));
  CHECK_EQ(n, 0);

  CHECK_OK(fs_detach_once(fd, buffer));
  close(fd);
  scratch_done(dir);
}

TEST(buffer_write_lands_in_file) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "bufw");
  path_join(path, sizeof(path), dir, "f");

  int shm;
  u8 *mem = buffer_new(&shm);
  pattern_fill(mem, FILE_BYTES, 9, 0);
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE_POSIX(fd);
  u64 buffer;
  REQUIRE_OK(fs_attach_once(fd, shm, BUFFER_BYTES, &buffer));

  size_t total = 0;
  while (total < FILE_BYTES) {
    size_t n = 0;
    REQUIRE_OK(write_buf(fd, buffer, total, FILE_BYTES - total, total, &n));
    REQUIRE(n > 0);
    total += n;
  }
  close(fd);

  check_file(path, mem, FILE_BYTES);
  scratch_done(dir);
}

TEST(buffer_bad_requests_refused) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "bufe");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "0123456789", 10));

  int shm;
  (void)buffer_new(&shm);
  int fd = open(path, O_RDWR);
  REQUIRE_POSIX(fd);
  u64 buffer;
  size_t n = 0;
  CHECK_ERR(fs_attach_once(fd, shm, 0, &buffer), ERROR_INVALID_ARGUMENT);
  CHECK(ERROR_SUCCESS != fs_attach_once(fd, shm, 2 * BUFFER_BYTES, &buffer));
  REQUIRE_OK(fs_attach_once(fd, shm, BUFFER_BYTES, &buffer));

  CHECK_ERR(read_buf(fd, buffer + 1, 0, 10, 0, &n), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(read_buf(fd, buffer, BUFFER_BYTES - 4, 10, 0, &n),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(read_buf(fd, buffer, BUFFER_BYTES + 1, 0, 0, &n),
            ERROR_INVALID_ARGUMENT);
  CHECK_ERR(write_buf(fd, buffer, BUFFER_BYTES - 4, 10, 0, &n),
            ERROR_INVALID_ARGUMENT);

  // Each attach of one object is its own buffer.
  u64 second;
  CHECK_OK(fs_attach_once(fd, shm, 4096, &second));
  CHECK(second != buffer);
  CHECK_ERR(read_buf(fd, second, 4090, 10, 0, &n), ERROR_INVALID_ARGUMENT);
  CHECK_OK(read_buf(fd, second, 0, 10, 0, &n));
  CHECK_EQ(n, 10);

  CHECK_OK(fs_detach_once(fd, buffer));
  CHECK_ERR(fs_detach_once(fd, buffer), ERROR_INVALID_ARGUMENT);
  CHECK_ERR(read_buf(fd, buffer, 0, 10, 0, &n), ERROR_INVALID_ARGUMENT);
  close(fd);
  scratch_done(dir);
}

// Past the server's block cache, so the read goes from the device to the
// object without being cached.
#define LONG_BYTES ((9u << 20) + 1234)
#define LONG_HOLE_START (5u << 20)
#define LONG_HOLE_END (6u << 20)
#define LONG_SHM_BYTES (16u << 20)

static uint8_t *long_file_make(const char *path) {
  uint8_t *want = malloc(LONG_BYTES);
  REQUIRE(want);
  pattern_fill(want, LONG_BYTES, 11, 0);
  memset(want + LONG_HOLE_START, 0, LONG_HOLE_END - LONG_HOLE_START);

  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE_POSIX(fd);
  REQUIRE(write_all(fd, want, LONG_HOLE_START));
  REQUIRE_EQ(lseek(fd, LONG_HOLE_END, SEEK_SET), LONG_HOLE_END);
  REQUIRE(write_all(fd, want + LONG_HOLE_END, LONG_BYTES - LONG_HOLE_END));
  CHECK_EQ(fsync(fd), 0);
  close(fd);
  return want;
}

// `count` bytes from `offset` through an attached buffer, asking again for
// the rest until the file ends. 0 reads to the end of the file.
static u8 *read_long(int fd, size_t count, size_t offset, u64 *out_length) {
  int shm;
  void *mapped = NULL;
  u64 buffer;
  size_t want = (0 == count) ? LONG_SHM_BYTES : count;
  size_t total = 0;
  REQUIRE(want <= LONG_SHM_BYTES);
  REQUIRE_OK(sa_shm_create(LONG_SHM_BYTES, &shm));
  REQUIRE_OK(sa_mmap(NULL, LONG_SHM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
                     shm, 0, &mapped));
  REQUIRE_OK(fs_attach_once(fd, shm, LONG_SHM_BYTES, &buffer));
  while (total < want) {
    size_t n = 0;
    REQUIRE_OK(read_buf(fd, buffer, total, want - total, offset + total, &n));
    if (0 == n) {
      break;
    }
    total += n;
  }
  REQUIRE_OK(fs_detach_once(fd, buffer));
  *out_length = total;
  return mapped;
}

static void check_bytes(const u8 *got, const uint8_t *want, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (got[i] != want[i]) {
      CHECK_MSG(false, "byte %zu of %zu: %02x, want %02x", i, n, got[i],
                want[i]);
      return;
    }
  }
}

TEST_CASE(read_buf_longer_than_cache_matches_file, 60000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "long");
  path_join(path, sizeof(path), dir, "f");
  uint8_t *want = long_file_make(path);

  int fd = open(path, O_RDONLY);
  REQUIRE_POSIX(fd);
  u64 length = 0;
  u8 *got = read_long(fd, 0, 0, &length);
  CHECK_EQ(length, LONG_BYTES);
  check_bytes(got, want, LONG_BYTES);

  // Unaligned at both ends, across the hole.
  size_t offset = (4u << 20) + 4099;
  size_t count = (4u << 20) + 777;
  got = read_long(fd, count, offset, &length);
  CHECK_EQ(length, count);
  check_bytes(got, want + offset, count);

  // Past the end is cut to the file.
  got = read_long(fd, LONG_BYTES, 4099, &length);
  CHECK_EQ(length, LONG_BYTES - 4099);
  check_bytes(got, want + 4099, LONG_BYTES - 4099);

  close(fd);
  free(want);
  scratch_done(dir);
}

struct truncater {
  const char *path;
};

static int truncate_repeatedly(void *arg) {
  struct truncater *t = arg;
  for (int i = 0; i < 40; i++) {
    int fd = open(t->path, O_WRONLY);
    if (-1 == fd) {
      return 1;
    }
    if (0 != ftruncate(fd, (off_t)((i % 2) ? LONG_BYTES : (6u << 20)))) {
      close(fd);
      return 2;
    }
    close(fd);
  }
  return 0;
}

// A read racing a truncate may be short or see zeroes for what was cut, but
// every byte it does return is the file's own or zero.
TEST_CASE(read_buf_survives_truncation, 120000, 0) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "longt");
  path_join(path, sizeof(path), dir, "f");
  uint8_t *want = long_file_make(path);

  struct truncater t = {path};
  int child = test_spawn(truncate_repeatedly, &t);
  int fd = open(path, O_RDONLY);
  REQUIRE_POSIX(fd);
  for (int round = 0; round < 6; round++) {
    u64 length = 0;
    u8 *got = read_long(fd, 0, 0, &length);
    CHECK(length <= LONG_BYTES);
    for (size_t i = 0; i < length; i++) {
      if (got[i] != want[i] && 0 != got[i]) {
        CHECK_MSG(false, "round %d byte %zu: %02x, want %02x or 0", round, i,
                  got[i], want[i]);
        break;
      }
    }
    (void)sa_munmap(got, LONG_SHM_BYTES);
  }
  close(fd);
  CHECK_EQ(test_wait(child, 60000), 0);
  free(want);
  scratch_done(dir);
}

// A relay has the file's server write the file's bytes to another od, here a
// second file, through a region smaller than the file.
TEST(relay_writes_file_to_another_od) {
  char dir[FS_PATH], from[FS_PATH], to[FS_PATH];
  scratch_make(dir, sizeof(dir), "relay");
  path_join(from, sizeof(from), dir, "from");
  path_join(to, sizeof(to), dir, "to");
  uint8_t *want = malloc(FILE_BYTES);
  REQUIRE(want);
  pattern_fill(want, FILE_BYTES, 11, 0);
  REQUIRE(make_file(from, want, FILE_BYTES));

  int shm;
  (void)buffer_new(&shm);
  int source = open(from, O_RDONLY);
  REQUIRE_POSIX(source);
  int sink = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE_POSIX(sink);
  u64 source_buffer;
  u64 sink_buffer;
  REQUIRE_OK(fs_attach_once(source, shm, BUFFER_BYTES, &source_buffer));
  REQUIRE_OK(fs_attach_once(sink, shm, BUFFER_BYTES, &sink_buffer));

  int reply_od;
  size_t total = 0;
  for (; total < FILE_BYTES;) {
    size_t n = 0;
    REQUIRE_OK(fs_relay_async(source, source_buffer, 4096, 65536,
                              FILE_BYTES - total, total, sink, sink_buffer,
                              total, &reply_od));
    REQUIRE_OK(fs_buf_result(reply_od, &n));
    if (0 == n) {
      break;
    }
    total += n;
  }
  CHECK_EQ(total, FILE_BYTES);

  // Past the end of the file there is nothing to move.
  size_t n = 1;
  REQUIRE_OK(fs_relay_async(source, source_buffer, 4096, 65536, 100, FILE_BYTES,
                            sink, sink_buffer, FILE_BYTES, &reply_od));
  CHECK_OK(fs_buf_result(reply_od, &n));
  CHECK_EQ(n, 0);

  // A region that leaves the buffer.
  REQUIRE_OK(fs_relay_async(source, source_buffer, BUFFER_BYTES - 100, 200, 10,
                            0, sink, sink_buffer, 0, &reply_od));
  CHECK_ERR(fs_buf_result(reply_od, &n), ERROR_RELAY_INIT_FAILED);

  CHECK_OK(fs_detach_once(source, source_buffer));
  CHECK_OK(fs_detach_once(sink, sink_buffer));
  close(source);
  close(sink);
  check_file(to, want, FILE_BYTES);
  free(want);
  scratch_done(dir);
}

// A server with no read into several ranges says so rather than reading
// into one of them.
TEST(buffer_read_into_ranges_is_refused_where_unsupported) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "bufv");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "0123456789", 10));

  int shm;
  u8 *mem = buffer_new(&shm);
  memset(mem, 0x55, 200);
  int fd = open(path, O_RDONLY);
  REQUIRE_POSIX(fd);
  u64 buffer;
  REQUIRE_OK(fs_attach_once(fd, shm, BUFFER_BYTES, &buffer));

  struct fs_buf_range ranges[2] = {{0, 5}, {100, 5}};
  int reply_od;
  size_t n = 0;
  REQUIRE_OK(fs_read_bufv_async(fd, buffer, ranges, 2, 0, &reply_od));
  CHECK_ERR(fs_buf_result(reply_od, &n), ERROR_OPERATION_NOT_SUPPORTED);
  CHECK_EQ(mem[0], 0x55);
  CHECK_EQ(mem[100], 0x55);
  CHECK_ERR(fs_read_bufv_async(fd, buffer, ranges, 0, 0, &reply_od),
            ERROR_INVALID_ARGUMENT);

  CHECK_OK(fs_detach_once(fd, buffer));
  close(fd);
  scratch_done(dir);
}

// A server with no write from several ranges says so rather than writing
// one of them.
TEST(buffer_write_from_ranges_is_refused_where_unsupported) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "bufwv");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "0123456789", 10));

  int shm;
  u8 *mem = buffer_new(&shm);
  memset(mem, 0x55, 200);
  int fd = open(path, O_RDWR);
  REQUIRE_POSIX(fd);
  u64 buffer;
  REQUIRE_OK(fs_attach_once(fd, shm, BUFFER_BYTES, &buffer));

  struct fs_buf_range ranges[2] = {{0, 5}, {100, 5}};
  int reply_od;
  size_t n = 0;
  REQUIRE_OK(fs_write_bufv_async(fd, buffer, ranges, 2, 0, &reply_od));
  CHECK_ERR(fs_buf_result(reply_od, &n), ERROR_OPERATION_NOT_SUPPORTED);
  CHECK_ERR(fs_write_bufv_async(fd, buffer, ranges, 0, 0, &reply_od),
            ERROR_INVALID_ARGUMENT);

  CHECK_OK(fs_detach_once(fd, buffer));
  close(fd);
  check_file(path, "0123456789", 10);
  scratch_done(dir);
}

// fs_buffer_read() and fs_buffer_write() move the bytes to and from where
// in the buffer the caller says, and nowhere else.
TEST(fs_buffer_transfers_where_asked) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "fsb");
  path_join(path, sizeof(path), dir, "f");
  uint8_t *want = malloc(FILE_BYTES);
  REQUIRE(want);
  pattern_fill(want, FILE_BYTES, 7, 0);
  REQUIRE(make_file(path, want, FILE_BYTES));

  int fd = open(path, O_RDWR);
  REQUIRE_POSIX(fd);
  struct fs_buffer b;
  REQUIRE_OK(fs_buffer_open(&b, fd, sa_default_allocator(), BUFFER_BYTES));

  // More than the file holds: every reply short of it is asked again.
  size_t n = 0;
  CHECK_OK(fs_buffer_read(&b, 0, BUFFER_BYTES, 0, &n));
  CHECK_EQ(n, FILE_BYTES);
  CHECK_EQ(pattern_find_mismatch(b.base, FILE_BYTES, 7, 0), -1);

  // Unaligned on both sides, past the first read, which it leaves alone.
  CHECK_OK(fs_buffer_read(&b, 400001, 5000, 777, &n));
  CHECK_EQ(n, 5000);
  CHECK_EQ(pattern_find_mismatch(b.base + 400001, 5000, 7, 777), -1);
  CHECK_EQ(pattern_find_mismatch(b.base, FILE_BYTES, 7, 0), -1);

  CHECK_OK(fs_buffer_read(&b, 0, 100, FILE_BYTES, &n));
  CHECK_EQ(n, 0);

  pattern_fill(b.base + 450000, 10000, 9, 0);
  CHECK_OK(fs_buffer_write(&b, 450000, 10000, 50, &n));
  CHECK_EQ(n, 10000);
  pattern_fill(want + 50, 10000, 9, 0);

  fs_buffer_close(&b);
  close(fd);
  check_file(path, want, FILE_BYTES);
  free(want);
  scratch_done(dir);
}

struct forked_read {
  int fd;
  const uint8_t *want;
};

static int read_in_child(void *arg) {
  struct forked_read *r = arg;
  uint8_t *got = malloc(FILE_BYTES);
  if (!got) {
    return 1;
  }
  if ((ssize_t)FILE_BYTES != pread(r->fd, got, FILE_BYTES, 0)) {
    return 2;
  }
  if (0 != memcmp(got, r->want, FILE_BYTES)) {
    return 3;
  }
  return 0;
}

// After fs_buffer_use() the POSIX calls carry the same bytes as before, in
// pieces of the buffer when a transfer is larger than it.
TEST(fs_buffer_use_carries_read_and_write) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "fsu");
  path_join(path, sizeof(path), dir, "f");
  uint8_t *want = malloc(FILE_BYTES);
  uint8_t *got = malloc(FILE_BYTES);
  REQUIRE(want && got);
  pattern_fill(want, FILE_BYTES, 11, 0);

  int allocator = sa_default_allocator();
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  REQUIRE_POSIX(fd);
  CHECK_ERR(fs_buffer_use(fd, allocator, 0, 0), ERROR_INVALID_ARGUMENT);
  REQUIRE_OK(fs_buffer_use(fd, allocator, 64u << 10, 16u << 10));
  CHECK_ERR(fs_buffer_use(fd, allocator, 4096, 4096), ERROR_INVALID_ARGUMENT);

  CHECK_EQ(write(fd, want, FILE_BYTES), (ssize_t)FILE_BYTES);
  CHECK_EQ(lseek(fd, 0, SEEK_SET), 0);
  memset(got, 0, FILE_BYTES);
  CHECK_EQ(read(fd, got, FILE_BYTES), (ssize_t)FILE_BYTES);
  CHECK_MEM_EQ(got, want, FILE_BYTES);
  CHECK_EQ(read(fd, got, 100), 0);

  CHECK_EQ(pread(fd, got, 5000, 777), 5000);
  CHECK_MEM_EQ(got, want + 777, 5000);

  pattern_fill(want + 100001, 20000, 12, 0);
  CHECK_EQ(pwrite(fd, want + 100001, 20000, 100001), 20000);
  CHECK_EQ(pread(fd, got, FILE_BYTES, 0), (ssize_t)FILE_BYTES);
  CHECK_MEM_EQ(got, want, FILE_BYTES);

  // A forked child reads the same fd without the buffer, and the parent's
  // still works afterwards.
  struct forked_read r = {fd, want};
  CHECK_EQ(isolated(read_in_child, &r, 10000), 0);
  memset(got, 0, FILE_BYTES);
  CHECK_EQ(pread(fd, got, FILE_BYTES, 0), (ssize_t)FILE_BYTES);
  CHECK_MEM_EQ(got, want, FILE_BYTES);

  close(fd);
  check_file(path, want, FILE_BYTES);

  // Closing forgot the buffer: the number is free to get another, here one
  // far smaller than the read.
  fd = open(path, O_RDONLY);
  REQUIRE_POSIX(fd);
  REQUIRE_OK(fs_buffer_use(fd, allocator, 4096, 0));
  memset(got, 0, FILE_BYTES);
  CHECK_EQ(read(fd, got, FILE_BYTES), (ssize_t)FILE_BYTES);
  CHECK_MEM_EQ(got, want, FILE_BYTES);
  close(fd);

  free(want);
  free(got);
  scratch_done(dir);
}
