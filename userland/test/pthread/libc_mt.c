// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"

#define THREADS 4

static volatile int go;

static void wait_for_go(void) {
  while (!go) {
    usleep(100);
  }
}

static void run_threads(void *(*fn)(void *)) {
  pthread_t t[THREADS];
  go = 0;
  for (int i = 0; i < THREADS; i++) {
    REQUIRE_EQ(pthread_create(&t[i], NULL, fn, (void *)(uptr)i), 0);
  }
  go = 1;
  for (int i = 0; i < THREADS; i++) {
    void *rv = (void *)1;
    CHECK_EQ(pthread_join(t[i], &rv), 0);
    CHECK_MSG(NULL == rv, "thread %d reported failure %llu", i,
              (unsigned long long)(uptr)rv);
  }
}

#define MALLOC_LIVE 64

// Each block is filled with its owner's tag and checked before it is freed,
// so two threads handed overlapping memory show up as a wrong byte.
static void *malloc_churn(void *arg) {
  u8 tag = (u8)(0x10 + (uptr)arg);
  u64 state = test_seed() ^ (uptr)arg;
  u8 *live[MALLOC_LIVE] = {0};
  size_t sizes[MALLOC_LIVE] = {0};
  wait_for_go();
  u64 rounds = test_scale(20000);
  for (u64 i = 0; i < rounds; i++) {
    int slot = (int)(test_rand(&state) % MALLOC_LIVE);
    if (live[slot]) {
      for (size_t b = 0; b < sizes[slot]; b++) {
        if (tag != live[slot][b]) {
          return (void *)(uptr)(0x1000 + b);
        }
      }
      free(live[slot]);
      live[slot] = NULL;
      continue;
    }
    u64 r = test_rand(&state);
    size_t size = (0 == r % 64) ? 4096 + r % 20000 : 1 + r % 1100;
    live[slot] = malloc(size);
    if (!live[slot]) {
      return (void *)2;
    }
    sizes[slot] = size;
    memset(live[slot], tag, size);
  }
  for (int s = 0; s < MALLOC_LIVE; s++) {
    free(live[s]);
  }
  return NULL;
}

TEST(malloc_from_threads) {
  run_threads(malloc_churn);
}

static volatile int errno_stage;

static void *errno_thread(void *arg) {
  (void)arg;
  errno = EINVAL;
  errno_stage = 1;
  while (2 != errno_stage) {
    usleep(100);
  }
  return (void *)(uptr)(EINVAL == errno ? 0 : 1);
}

TEST(errno_is_per_thread) {
  errno_stage = 0;
  errno = 0;
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, errno_thread, NULL), 0);
  while (1 != errno_stage) {
    usleep(100);
  }
  CHECK_EQ(errno, 0);
  errno = ENOENT;
  errno_stage = 2;
  void *rv = (void *)1;
  CHECK_EQ(pthread_join(t, &rv), 0);
  CHECK(NULL == rv);
  CHECK_EQ(errno, ENOENT);
}

#define LINES 400
static FILE *shared_stream;

static void *print_lines(void *arg) {
  int me = (int)(uptr)arg;
  wait_for_go();
  for (int i = 0; i < LINES; i++) {
    fprintf(shared_stream, "thread %d line %04d %s\n", me, i,
            "padding-to-make-the-line-long-enough-to-interleave");
  }
  return NULL;
}

static void check_lines(const char *text) {
  int next[THREADS] = {0};
  const char *p = text;
  int lines = 0;
  while (*p) {
    int me, n;
    char pad[64];
    if (3 != sscanf(p, "thread %d line %d %63s", &me, &n, pad) || me < 0 ||
        me >= THREADS) {
      CHECK_MSG(false, "line %d is torn: %.60s", lines, p);
      return;
    }
    CHECK_MSG(n == next[me], "thread %d line %d out of order", me, n);
    next[me] = n + 1;
    lines++;
    const char *nl = strchr(p, '\n');
    if (!nl) {
      CHECK_MSG(false, "missing newline after line %d", lines);
      return;
    }
    p = nl + 1;
  }
  CHECK_EQ(lines, THREADS * LINES);
}

TEST(stdio_lines_stay_whole_memstream) {
  char *buf = NULL;
  size_t len = 0;
  shared_stream = open_memstream(&buf, &len);
  REQUIRE(shared_stream);
  run_threads(print_lines);
  CHECK_EQ(fclose(shared_stream), 0);
  check_lines(buf);
  free(buf);
}

static void scratch_path(char *out, size_t size, const char *tag) {
  snprintf(out, size, "/pthread_%s_%u_%d", tag, (unsigned)test_instance(),
           (int)getpid());
}

TEST(stdio_lines_stay_whole_file) {
  char path[128];
  scratch_path(path, sizeof(path), "stdio");
  shared_stream = fopen(path, "w");
  REQUIRE(shared_stream);
  run_threads(print_lines);
  CHECK_EQ(fclose(shared_stream), 0);

  FILE *in = fopen(path, "r");
  REQUIRE(in);
  size_t cap = THREADS * LINES * 128;
  char *text = calloc(1, cap);
  REQUIRE(text);
  size_t got = fread(text, 1, cap - 1, in);
  fclose(in);
  CHECK_GT(got, 0);
  check_lines(text);
  free(text);
  unlink(path);
}

#define FILE_BYTES (48 * 1024)
static char read_path[128];

static u8 pattern(size_t i) {
  return (u8)(i * 131 + (i >> 9));
}

static void *read_back(void *arg) {
  (void)arg;
  wait_for_go();
  u8 *buf = malloc(4096);
  if (!buf) {
    return (void *)2;
  }
  u64 rounds = test_scale(40);
  for (u64 r = 0; r < rounds; r++) {
    int fd = open(read_path, O_RDONLY);
    if (fd < 0) {
      free(buf);
      return (void *)3;
    }
    for (size_t off = 0; off < FILE_BYTES; off += 4096) {
      ssize_t n = pread(fd, buf, 4096, (off_t)off);
      if (4096 != n) {
        close(fd);
        free(buf);
        return (void *)4;
      }
      for (size_t i = 0; i < 4096; i++) {
        if (pattern(off + i) != buf[i]) {
          close(fd);
          free(buf);
          return (void *)5;
        }
      }
    }
    close(fd);
  }
  free(buf);
  return NULL;
}

TEST(file_reads_from_threads) {
  scratch_path(read_path, sizeof(read_path), "read");
  FILE *f = fopen(read_path, "w");
  REQUIRE(f);
  for (size_t i = 0; i < FILE_BYTES; i++) {
    fputc(pattern(i), f);
  }
  REQUIRE_EQ(fclose(f), 0);
  run_threads(read_back);
  unlink(read_path);
}

static void *one_read(void *arg) {
  (void)arg;
  struct stat st;
  return (void *)(uptr)(0 == stat(read_path, &st) && FILE_BYTES == st.st_size
                            ? 0
                            : 1);
}

TEST(file_io_from_short_lived_threads) {
  scratch_path(read_path, sizeof(read_path), "short");
  FILE *f = fopen(read_path, "w");
  REQUIRE(f);
  for (size_t i = 0; i < FILE_BYTES; i++) {
    fputc(pattern(i), f);
  }
  REQUIRE_EQ(fclose(f), 0);
  u64 rounds = test_scale(200);
  for (u64 i = 0; i < rounds; i++) {
    pthread_t t;
    REQUIRE_EQ(pthread_create(&t, NULL, one_read, NULL), 0);
    void *rv = (void *)1;
    CHECK_EQ(pthread_join(t, &rv), 0);
    REQUIRE(NULL == rv);
  }
  unlink(read_path);
}

static volatile int churn_stop;

static void *churn_until_stopped(void *arg) {
  (void)arg;
  char line[64];
  // The pause lets a fork in on one core, where nothing else runs until a
  // tick preempts a churner that is usually inside malloc.
  for (u64 n = 1; !churn_stop; n++) {
    if (0 == n % 64) {
      usleep(50);
    }
    void *p = malloc(1 + (uptr)arg * 300);
    snprintf(line, sizeof(line), "%p", p);
    free(p);
    void *big = malloc(9000);
    free(big);
  }
  return NULL;
}

static int child_uses_libc(void *arg) {
  (void)arg;
  for (int i = 0; i < 50; i++) {
    void *p = malloc(100 + i);
    if (!p) {
      return 1;
    }
    free(p);
  }
  char *buf = NULL;
  size_t len = 0;
  FILE *m = open_memstream(&buf, &len);
  if (!m) {
    return 2;
  }
  fprintf(m, "child %d", 7);
  fclose(m);
  int ok = 0 == strcmp(buf, "child 7");
  free(buf);
  return ok ? 0 : 3;
}

TEST(fork_while_threads_allocate) {
  churn_stop = 0;
  pthread_t t[THREADS];
  for (int i = 0; i < THREADS; i++) {
    REQUIRE_EQ(pthread_create(&t[i], NULL, churn_until_stopped, (void *)(uptr)i),
               0);
  }
  u64 rounds = test_scale(30);
  for (u64 i = 0; i < rounds; i++) {
    int p = test_spawn(child_uses_libc, NULL);
    int code = test_wait(p, 3000);
    CHECK_MSG(0 == code, "fork %llu: child exited %d",
              (unsigned long long)i, code);
    if (0 != code) {
      break;
    }
  }
  churn_stop = 1;
  for (int i = 0; i < THREADS; i++) {
    CHECK_EQ(pthread_join(t[i], NULL), 0);
  }
}

static void *exit_whole_process(void *arg) {
  _exit((int)(uptr)arg);
}

static int thread_calls__exit(void *arg) {
  (void)arg;
  pthread_t t;
  if (0 != pthread_create(&t, NULL, exit_whole_process, (void *)42)) {
    return 1;
  }
  for (;;) {
    usleep(100000);
  }
}

TEST(_exit_from_thread_ends_process) {
  int p = test_spawn(thread_calls__exit, NULL);
  CHECK_EQ(test_wait(p, 3000), 42);
}
