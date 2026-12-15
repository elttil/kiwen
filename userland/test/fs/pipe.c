// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "harness.h"
#include "util.h"

static void pipe_ok(int fd[2]) {
  if (0 != pipe(fd)) {
    test_check_fail(__FILE__, __LINE__, "pipe: %s (errno %d)", strerror(errno),
                    errno);
    test_abort();
  }
}

static short poll_one(int fd, short events, int timeout) {
  struct pollfd p = {.fd = fd, .events = events, .revents = 0};
  int r = poll(&p, 1, timeout);
  if (r < 0) {
    test_check_fail(__FILE__, __LINE__, "poll: %s (errno %d)", strerror(errno),
                    errno);
    return 0;
  }
  return p.revents;
}

TEST(pipe_roundtrip_and_fstat) {
  int fd[2];
  pipe_ok(fd);
  char buf[64] = {0};
  CHECK_EQ(write(fd[1], "hello pipe", 10), 10);
  CHECK_EQ(read(fd[0], buf, sizeof(buf)), 10);
  CHECK_MEM_EQ(buf, "hello pipe", 10);
  for (int i = 0; i < 100; i++) {
    uint8_t c = (uint8_t)i;
    CHECK_EQ(write(fd[1], &c, 1), 1);
  }
  for (int i = 0; i < 100; i++) {
    uint8_t c = 0;
    CHECK_EQ(read(fd[0], &c, 1), 1);
    if (c != (uint8_t)i) {
      CHECK_MSG(false, "byte %d came back as %d", i, c);
      break;
    }
  }
  struct stat st;
  CHECK_POSIX(fstat(fd[0], &st));
  CHECK(S_ISFIFO(st.st_mode));
  CHECK_POSIX(fstat(fd[1], &st));
  CHECK(S_ISFIFO(st.st_mode));
  close(fd[0]);
  close(fd[1]);
}

static int late_writer(void *arg) {
  int *fd = arg;
  close(fd[0]);
  sleep_ms(200);
  bool ok = write_all(fd[1], "late", 4);
  close(fd[1]);
  return ok ? 0 : 1;
}

TEST(pipe_eof_once_every_writer_is_gone) {
  int fd[2];
  pipe_ok(fd);
  CHECK_EQ(write(fd[1], "abc", 3), 3);
  int child = test_spawn(late_writer, fd);
  close(fd[1]);
  char buf[16] = {0};
  CHECK_EQ(read_full(fd[0], buf, sizeof(buf)), 7);
  CHECK_MEM_EQ(buf, "abclate", 7);
  CHECK_EQ(read(fd[0], buf, sizeof(buf)), 0);
  CHECK_EQ(read(fd[0], buf, sizeof(buf)), 0);
  CHECK_EQ(test_wait(child, 5000), 0);
  close(fd[0]);
}

TEST(pipe_write_after_reader_closes_is_epipe) {
#ifdef SIGPIPE
  signal(SIGPIPE, SIG_IGN);
#endif
  int fd[2];
  pipe_ok(fd);
  close(fd[0]);
  int tries = 0;
  errno = 0;
  for (; tries < 200; tries++) {
    if (-1 == write(fd[1], "x", 1)) {
      break;
    }
    sleep_ms(5);
  }
  CHECK_MSG(tries < 200, "200 writes after the reader closed all succeeded");
  CHECK_EQ(errno, EPIPE);
  close(fd[1]);
}

#define PIPE_BULK (4u << 20)

static int bulk_reader(void *arg) {
  int *fd = arg;
  close(fd[1]);
  static uint8_t buf[50000];
  size_t total = 0;
  for (;;) {
    ssize_t r = read(fd[0], buf, sizeof(buf));
    if (r < 0) {
      return 2;
    }
    if (0 == r) {
      break;
    }
    if (-1 != pattern_find_mismatch(buf, (size_t)r, 21, total)) {
      return 3;
    }
    total += (size_t)r;
  }
  close(fd[0]);
  return PIPE_BULK == total ? 0 : 4;
}

TEST_CASE(pipe_bulk_transfer_to_a_child, 60000, 0) {
  int fd[2];
  pipe_ok(fd);
  int child = test_spawn(bulk_reader, fd);
  close(fd[0]);
  uint64_t rng = test_seed();
  static uint8_t buf[100000];
  for (size_t sent = 0; sent < PIPE_BULK;) {
    size_t n = 1 + test_rand(&rng) % sizeof(buf);
    if (n > PIPE_BULK - sent) {
      n = PIPE_BULK - sent;
    }
    pattern_fill(buf, n, 21, sent);
    if (!write_all(fd[1], buf, n)) {
      CHECK_MSG(false, "write at %zu: %s (errno %d)", sent, strerror(errno),
                errno);
      break;
    }
    sent += n;
  }
  close(fd[1]);
  CHECK_EQ(test_wait(child, 50000), 0);
}

struct small_writes {
  int fd[2];
  uint64_t seed;
  uint64_t count;
};

static size_t small_write_size(uint64_t *rng) {
  return 1 + test_rand(rng) % 7;
}

static int small_writer(void *arg) {
  struct small_writes *s = arg;
  close(s->fd[0]);
  uint64_t rng = s->seed;
  size_t off = 0;
  for (uint64_t i = 0; i < s->count; i++) {
    uint8_t buf[8];
    size_t n = small_write_size(&rng);
    pattern_fill(buf, n, 22, off);
    if ((ssize_t)n != write(s->fd[1], buf, n)) {
      return 2;
    }
    off += n;
  }
  close(s->fd[1]);
  return 0;
}

TEST_CASE(pipe_many_small_writes_arrive_in_order, 60000, 0) {
  struct small_writes s = {.seed = test_seed(), .count = test_scale(3000)};
  pipe_ok(s.fd);
  int child = test_spawn(small_writer, &s);
  close(s.fd[1]);
  uint64_t rng = s.seed;
  size_t want = 0;
  for (uint64_t i = 0; i < s.count; i++) {
    want += small_write_size(&rng);
  }
  static uint8_t buf[4096];
  size_t got = 0;
  for (;;) {
    ssize_t r = read(s.fd[0], buf, sizeof(buf));
    if (r <= 0) {
      CHECK_MSG(0 == r, "read: %s (errno %d)", strerror(errno), errno);
      break;
    }
    if (-1 != pattern_find_mismatch(buf, (size_t)r, 22, got)) {
      CHECK_MSG(false, "out-of-order bytes near offset %zu", got);
      break;
    }
    got += (size_t)r;
  }
  CHECK_EQ(got, want);
  CHECK_EQ(test_wait(child, 30000), 0);
  close(s.fd[0]);
}

#define RECORD 4000
#define RECORDS 100

struct record_writer {
  int fd[2];
  char letter;
};

static int record_writer(void *arg) {
  struct record_writer *w = arg;
  close(w->fd[0]);
  static uint8_t rec[RECORD];
  memset(rec, w->letter, sizeof(rec));
  for (uint32_t seq = 0; seq < RECORDS; seq++) {
    memcpy(rec + 1, &seq, sizeof(seq));
    if (RECORD != write(w->fd[1], rec, sizeof(rec))) {
      return 2;
    }
  }
  close(w->fd[1]);
  return 0;
}

TEST_CASE(pipe_writes_of_4000_bytes_never_interleave, 30000, 0) {
  struct record_writer a, b;
  pipe_ok(a.fd);
  memcpy(b.fd, a.fd, sizeof(a.fd));
  a.letter = 'A';
  b.letter = 'B';
  int pa = test_spawn(record_writer, &a);
  int pb = test_spawn(record_writer, &b);
  close(a.fd[1]);

  static uint8_t rec[RECORD];
  uint32_t next[2] = {0, 0};
  for (;;) {
    ssize_t r = read_full(a.fd[0], rec, sizeof(rec));
    if (0 == r) {
      break;
    }
    if (RECORD != r || ('A' != rec[0] && 'B' != rec[0])) {
      CHECK_MSG(false, "short or foreign record: %ld bytes, first %02x",
                (long)r, rec[0]);
      break;
    }
    int w = rec[0] - 'A';
    uint32_t seq;
    memcpy(&seq, rec + 1, sizeof(seq));
    CHECK_MSG(seq == next[w], "writer %c: seq %u, expected %u", rec[0], seq,
              next[w]);
    next[w] = seq + 1;
    for (size_t i = 1 + sizeof(seq); i < RECORD; i++) {
      if (rec[i] != rec[0]) {
        CHECK_MSG(false, "record from %c interleaved at byte %zu", rec[0], i);
        break;
      }
    }
  }
  CHECK_EQ(next[0], RECORDS);
  CHECK_EQ(next[1], RECORDS);
  CHECK_EQ(test_wait(pa, 20000), 0);
  CHECK_EQ(test_wait(pb, 20000), 0);
  close(a.fd[0]);
}

TEST(pipe_nonblocking_read_and_write) {
  int fd[2];
  pipe_ok(fd);
  CHECK_POSIX(fcntl(fd[0], F_SETFL, O_NONBLOCK));
  CHECK(fcntl(fd[0], F_GETFL) & O_NONBLOCK);
  char buf[16];
  errno = 0;
  CHECK_EQ(read(fd[0], buf, sizeof(buf)), -1);
  CHECK_EQ(errno, EAGAIN);
  CHECK_EQ(write(fd[1], "hello", 5), 5);
  CHECK_EQ(read(fd[0], buf, sizeof(buf)), 5);
  errno = 0;
  CHECK_EQ(read(fd[0], buf, sizeof(buf)), -1);
  CHECK_EQ(errno, EAGAIN);

  CHECK_POSIX(fcntl(fd[1], F_SETFL, O_NONBLOCK));
  static char chunk[4096];
  memset(chunk, 'b', sizeof(chunk));
  size_t total = 0;
  for (;;) {
    ssize_t n = write(fd[1], chunk, sizeof(chunk));
    if (n < 0) {
      CHECK_EQ(errno, EAGAIN);
      break;
    }
    CHECK_EQ(n, sizeof(chunk));
    total += (size_t)n;
    if (total > (1u << 20)) {
      CHECK_MSG(false, "a non-blocking writer never filled the pipe");
      break;
    }
  }
  CHECK_GT(total, 0);
  test_note("pipe held %zu bytes", total);
  static char drain[8192];
  CHECK_GT(read(fd[0], drain, sizeof(drain)), 0);
  CHECK_EQ(write(fd[1], chunk, sizeof(chunk)), sizeof(chunk));
  close(fd[0]);
  close(fd[1]);
}

TEST(pipe_is_not_seekable) {
  int fd[2];
  pipe_ok(fd);
  CHECK_EQ(write(fd[1], "ab", 2), 2);
  errno = 0;
  CHECK_EQ(lseek(fd[0], 0, SEEK_CUR), (off_t)-1);
  CHECK_EQ(errno, ESPIPE);
  errno = 0;
  CHECK_EQ(lseek(fd[1], 10, SEEK_SET), (off_t)-1);
  CHECK_EQ(errno, ESPIPE);
  char buf[2];
  errno = 0;
  ssize_t r = pread(fd[0], buf, 2, 0);
  CHECK_EQ(r, -1);
  CHECK_EQ(errno, ESPIPE);
  if (-1 == r) {
    CHECK_EQ(read(fd[0], buf, 2), 2);
    CHECK_MEM_EQ(buf, "ab", 2);
  }
  close(fd[0]);
  close(fd[1]);
}

TEST(poll_reports_pipe_readiness) {
  int fd[2];
  pipe_ok(fd);
  CHECK_EQ(poll_one(fd[0], POLLIN, 0), 0);
  CHECK_EQ(poll_one(fd[1], POLLOUT, 0), POLLOUT);
  CHECK_EQ(write(fd[1], "x", 1), 1);
  CHECK_EQ(poll_one(fd[0], POLLIN, 0), POLLIN);
  CHECK_EQ(poll_one(fd[0], POLLIN, 0), POLLIN);
  char c;
  CHECK_EQ(read(fd[0], &c, 1), 1);
  CHECK_EQ(poll_one(fd[0], POLLIN, 0), 0);
  close(fd[1]);
  short re = poll_one(fd[0], POLLIN, 2000);
  CHECK_MSG(re & POLLHUP, "read end after the writer closed: revents 0x%x", re);
  close(fd[0]);

  int g[2];
  pipe_ok(g);
  close(g[0]);
  for (int i = 0; i < 50; i++) {
    re = poll_one(g[1], POLLOUT, 2000);
    if (re & POLLERR) {
      break;
    }
    sleep_ms(20);
  }
  CHECK_MSG(re & POLLERR, "write end after the reader closed: revents 0x%x",
            re);
  close(g[1]);
}

TEST_CASE(poll_timeouts_are_honoured, 20000, TEST_NO_STRESS) {
  int fd[2];
  pipe_ok(fd);
  uint64_t t0 = test_now_ns();
  CHECK_EQ(poll_one(fd[0], POLLIN, 200), 0);
  uint64_t ms = elapsed_ms(t0);
  CHECK_MSG(ms >= 190 && ms < 1500, "poll(200) returned after %llu ms",
            (unsigned long long)ms);

  t0 = test_now_ns();
  CHECK_EQ(poll_one(fd[0], POLLIN, 0), 0);
  ms = elapsed_ms(t0);
  CHECK_MSG(ms < 500, "poll(0) took %llu ms", (unsigned long long)ms);

  t0 = test_now_ns();
  CHECK_EQ(poll(NULL, 0, 100), 0);
  ms = elapsed_ms(t0);
  CHECK_MSG(ms >= 90 && ms < 1500, "poll(NULL, 0, 100) took %llu ms",
            (unsigned long long)ms);
  close(fd[0]);
  close(fd[1]);
}

static int delayed_write(void *arg) {
  int *fd = arg;
  close(fd[0]);
  sleep_ms(150);
  bool ok = 1 == write(fd[1], "w", 1);
  close(fd[1]);
  return ok ? 0 : 1;
}

TEST(poll_wakes_when_data_arrives) {
  int fd[2];
  pipe_ok(fd);
  uint64_t t0 = test_now_ns();
  int child = test_spawn(delayed_write, fd);
  close(fd[1]);
  short re = poll_one(fd[0], POLLIN, 8000);
  uint64_t ms = elapsed_ms(t0);
  CHECK_MSG(re & POLLIN, "revents 0x%x after %llu ms", re,
            (unsigned long long)ms);
  CHECK_MSG(ms >= 100, "poll returned after %llu ms, before the write",
            (unsigned long long)ms);
  char c;
  CHECK_EQ(read(fd[0], &c, 1), 1);
  CHECK_EQ(test_wait(child, 5000), 0);
  close(fd[0]);
}

TEST(poll_on_several_fds_reports_only_the_ready_ones) {
  char dir[FS_PATH], path[FS_PATH];
  scratch_make(dir, sizeof(dir), "pollmany");
  path_join(path, sizeof(path), dir, "f");
  REQUIRE(make_file(path, "x", 1));
  int p[3][2];
  for (int i = 0; i < 3; i++) {
    pipe_ok(p[i]);
  }
  int file = open(path, O_RDWR);
  REQUIRE_POSIX(file);
  const int dead = 900;
  CHECK_EQ(write(p[1][1], "x", 1), 1);

  struct pollfd fds[] = {
      {p[0][0], POLLIN, 0}, {p[1][0], POLLIN, 0},        {p[2][0], POLLIN, 0},
      {-1, POLLIN, 0},      {file, POLLIN | POLLOUT, 0}, {p[2][1], POLLOUT, 0},
      {dead, POLLIN, 0},
  };
  const short want[] = {0, POLLIN, 0, 0, POLLIN | POLLOUT, POLLOUT, POLLNVAL};
  const nfds_t nfds = sizeof(fds) / sizeof(fds[0]);
  CHECK_EQ(poll(fds, nfds, 0), 4);
  for (nfds_t i = 0; i < nfds; i++) {
    CHECK_MSG(fds[i].revents == want[i],
              "timeout 0: fd %d revents 0x%x, want 0x%x", fds[i].fd,
              fds[i].revents, want[i]);
  }
  int n = poll(fds, nfds, 2000);
  CHECK_MSG(n >= 1 && n <= 4, "timeout 2000: %d ready", n);
  for (nfds_t i = 0; i < nfds; i++) {
    CHECK_MSG(0 == (fds[i].revents & ~want[i]),
              "timeout 2000: fd %d revents 0x%x, want at most 0x%x", fds[i].fd,
              fds[i].revents, want[i]);
  }
  for (int i = 0; i < 3; i++) {
    close(p[i][0]);
    close(p[i][1]);
  }
  close(file);
  scratch_done(dir);
}
