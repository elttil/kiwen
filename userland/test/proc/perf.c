// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <mount_table.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/usage.h>
#include <sys/usageproto.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static void sleep_accuracy(u64 ms, int rounds, const char *avg_key,
                           const char *max_key) {
  u64 sum = 0, max = 0;
  for (int i = 0; i < rounds; i++) {
    u64 start = test_now_ns();
    msleep(ms);
    u64 us = (test_now_ns() - start) / 1000;
    sum += us;
    max = us > max ? us : max;
  }
  test_metric(avg_key, (int64_t)(sum / rounds));
  test_metric(max_key, (int64_t)max);
}

TEST_CASE(metric_sleep_accuracy, 30000, TEST_NO_STRESS) {
  sleep_accuracy(1, 50, "msleep_1ms_avg_us", "msleep_1ms_max_us");
  sleep_accuracy(16, 20, "msleep_16ms_avg_us", "msleep_16ms_max_us");
}

static int find_usaged(void) {
  int od;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/usage", &od, &remainder) ||
      '\0' != *remainder) {
    test_skip("no /ipc/usage in the mount table");
  }
  return od;
}

static void system_sample(int od, struct usage_system *out) {
  struct usage_request req = {.op = USAGE_OP_SYSTEM};
  size_t length = 0;
  REQUIRE_OK(
      fs_control_once(od, &req, sizeof(req), out, sizeof(*out), &length));
  REQUIRE_EQ(length, sizeof(*out));
}

// Every core's busy share while this test sleeps and nothing else runs.
TEST_CASE(metric_idle_core_busy, 30000, TEST_NO_STRESS | TEST_SERIAL) {
  int od = find_usaged();
  static struct usage_system a, b;
  system_sample(od, &a);
  msleep(5000);
  system_sample(od, &b);
  u64 busy = 0, total = 0;
  for (int c = 0; c < USAGE_MAX_CORES; c++) {
    if (b.cores_online & ((u64)1 << c)) {
      u64 core_busy = b.core_busy_us[c] - a.core_busy_us[c];
      busy += core_busy;
      total += core_busy + b.core_idle_us[c] - a.core_idle_us[c];
    }
  }
  REQUIRE(total > 0);
  test_metric("idle_core_busy_permille", (int64_t)(busy * 1000 / total));
}

#define BUSY_SPINNERS 3
#define FORKS 50

TEST_CASE(metric_fork_wait_beside_busy_cores, 60000,
          TEST_NO_STRESS | TEST_SERIAL) {
  int spinners[BUSY_SPINNERS];
  for (int i = 0; i < BUSY_SPINNERS; i++) {
    pid_t pid = fork_handle(&spinners[i]);
    REQUIRE_POSIX(pid);
    if (0 == pid) {
      for (;;) {
      }
    }
  }
  u64 start = test_now_ns();
  for (int i = 0; i < FORKS; i++) {
    int child;
    pid_t pid = fork_handle(&child);
    REQUIRE_POSIX(pid);
    if (0 == pid) {
      _exit(0);
    }
    CHECK_OK(waitod(child, NULL, NULL));
    close(child);
  }
  u64 ns = (test_now_ns() - start) / FORKS;
  for (int i = 0; i < BUSY_SPINNERS; i++) {
    CHECK_EQ(kill_and_reap(spinners[i], 5000), TASK_KILL_EXIT_CODE);
  }
  test_metric("fork_wait_beside_3_spinners_ns", (int64_t)ns);
}

#define SNAPSHOT_CALLS 2000
#define SNAPSHOT_CHILDREN 16
#define USAGED_CALLS 300

static struct usage_process records[USAGE_SNAPSHOT_MAX];

static u64 time_snapshot(int self) {
  u64 total = 0;
  u64 start = test_now_ns();
  for (int i = 0; i < SNAPSHOT_CALLS; i++) {
    REQUIRE_OK(sa_process_snapshot(self, records, USAGE_SNAPSHOT_MAX, &total));
  }
  return (test_now_ns() - start) / SNAPSHOT_CALLS;
}

static u64 time_usaged(int od, u32 op, void *reply, size_t size) {
  struct usage_request req = {.op = op};
  size_t length = 0;
  u64 start = test_now_ns();
  for (int i = 0; i < USAGED_CALLS; i++) {
    REQUIRE_OK(fs_control_once(od, &req, sizeof(req), reply, size, &length));
  }
  return (test_now_ns() - start) / USAGED_CALLS;
}

TEST_CASE(metric_usage_snapshot_cost, 60000, TEST_NO_STRESS) {
  int self;
  REQUIRE_OK(sa_process_self(&self));
  test_metric("usage_snapshot_self_ns", (int64_t)time_snapshot(self));

  int children[SNAPSHOT_CHILDREN];
  for (int i = 0; i < SNAPSHOT_CHILDREN; i++) {
    pid_t pid = fork_handle(&children[i]);
    REQUIRE_POSIX(pid);
    if (0 == pid) {
      msleep(60000);
      _exit(0);
    }
  }
  test_metric("usage_snapshot_16_children_ns", (int64_t)time_snapshot(self));
  for (int i = 0; i < SNAPSHOT_CHILDREN; i++) {
    CHECK_EQ(kill_and_reap(children[i], 5000), TASK_KILL_EXIT_CODE);
  }
  close(self);

  int od = find_usaged();
  static struct usage_system system;
  static struct usage_processes_reply processes;
  test_metric(
      "usaged_system_ns",
      (int64_t)time_usaged(od, USAGE_OP_SYSTEM, &system, sizeof(system)));
  test_metric("usaged_processes_ns",
              (int64_t)time_usaged(od, USAGE_OP_PROCESSES, &processes,
                                   sizeof(processes)));
}

#define OKSH_RUNS 300

// From fork to reap, with the output read off a pipe as the shell writes it.
static u64 oksh_echo_ns(void) {
  char *argv[] = {"/bin/oksh", "-c", "echo hello world", NULL};
  int ends[2];
  REQUIRE_POSIX(pipe(ends));
  fflush(NULL);
  u64 start = test_now_ns();
  int child;
  pid_t pid = fork_handle(&child);
  REQUIRE_POSIX(pid);
  if (0 == pid) {
    close(ends[0]);
    if (1 != ends[1]) {
      dup2(ends[1], 1);
      close(ends[1]);
    }
    execv(argv[0], argv);
    _exit(CHILD_EXEC_RETURNED);
  }
  close(ends[1]);
  char out[32];
  size_t length = 0;
  for (;;) {
    ssize_t n = read(ends[0], out + length, sizeof(out) - 1 - length);
    if (n <= 0) {
      break;
    }
    length += (size_t)n;
  }
  u8 code = 0;
  CHECK_OK(waitod(child, &code, NULL));
  u64 ns = test_now_ns() - start;
  close(child);
  close(ends[0]);
  out[length] = '\0';
  CHECK_EQ(code, 0);
  CHECK_STR_EQ(out, "hello world\n");
  return ns;
}

static int u64_compare(const void *a, const void *b) {
  u64 x = *(const u64 *)a;
  u64 y = *(const u64 *)b;
  return (x > y) - (x < y);
}

// The median and minimum, as runs right after boot are slowed by services
// still starting.
TEST_CASE(metric_oksh_echo, 60000, TEST_NO_STRESS | TEST_SERIAL) {
  // Fetches oksh from the disk for the runs after.
  (void)oksh_echo_ns();

  static u64 ns[OKSH_RUNS];
  for (int i = 0; i < OKSH_RUNS; i++) {
    ns[i] = oksh_echo_ns();
  }
  qsort(ns, OKSH_RUNS, sizeof(ns[0]), u64_compare);
  test_metric("oksh_echo_median_us", (int64_t)(ns[OKSH_RUNS / 2] / 1000));
  test_metric("oksh_echo_min_us", (int64_t)(ns[0] / 1000));
}
