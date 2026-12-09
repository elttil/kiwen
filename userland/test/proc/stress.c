// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uptime.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

#define CHURN_WORKERS 4

static int churn_worker(void *arg) {
  u64 rounds = test_scale(100);
  u64 seed = test_seed() ^ (u64)(uintptr_t)arg;
  for (u64 i = 0; i < rounds; i++) {
    int want = (int)(test_rand(&seed) % 200);
    int child = -1;
    pid_t pid = fork_handle(&child);
    if (-1 == pid) {
      test_check_fail(__FILE__, __LINE__, "fork %llu failed: errno %d",
                      (unsigned long long)i, errno);
      return 1;
    }
    if (0 == pid) {
      if (want & 1) {
        msleep(want % 3);
      }
      exit(want);
    }
    u8 code = 0;
    pid_t reaped = 0;
    err_t e = waitod(child, &code, &reaped);
    close(child);
    if (ERROR_SUCCESS != e || code != want || reaped != pid) {
      test_check_fail(__FILE__, __LINE__,
                      "round %llu: %s (%d), code %d want %d, pid %d want %d",
                      (unsigned long long)i, error_name(e), e, code, want,
                      reaped, pid);
      return 1;
    }
  }
  return 0;
}

TEST_CASE(stress_fork_exit_wait_churn, 60000, 0) {
  int workers[CHURN_WORKERS];
  for (int i = 0; i < CHURN_WORKERS; i++) {
    workers[i] = test_spawn(churn_worker, (void *)(uintptr_t)(i + 1));
  }
  for (int i = 0; i < CHURN_WORKERS; i++) {
    CHECK_EQ(test_wait(workers[i], 120000), 0);
  }
}

static int fork_forever(void *arg) {
  for (;;) {
    int child = -1;
    pid_t pid = fork_handle(&child);
    if (0 == pid) {
      exit(0);
    }
    if (-1 != pid) {
      UNUSED(waitod(child, NULL, NULL));
      close(child);
    }
  }
  return 0;
}

TEST_CASE(stress_kill_while_forking, 60000, 0) {
  u64 rounds = test_scale(20);
  u64 seed = test_seed();
  for (u64 i = 0; i < rounds; i++) {
    int child = test_spawn(fork_forever, NULL);
    msleep(test_rand(&seed) % 20);
    int code = kill_and_reap(child, 5000);
    CHECK_MSG(TASK_KILL_EXIT_CODE == code, "round %llu: exit %d",
              (unsigned long long)i, code);
    if (TASK_KILL_EXIT_CODE != code) {
      break;
    }
  }
}

static volatile int storm_count;

static void storm_handler(int signo) {
  storm_count++;
}

static int syscalls_under_storm(void *arg) {
  storm_count = 0;
  if (SIG_ERR == signal(SIGTERM, storm_handler) ||
      SIG_ERR == signal(SIGINT, storm_handler)) {
    return CHILD_NO_HANDLER;
  }
  int r, w;
  if (ERROR_SUCCESS != sa_channel(&r, &w)) {
    return CHILD_WAIT_FAILED;
  }
  pid_t me = getpid();
  ready_signal(arg);
  u64 rounds = test_scale(20000);
  u64 last_ms = 0;
  for (u64 i = 0; i < rounds; i++) {
    u64 ms = 0;
    if (ERROR_SUCCESS != sa_uptime_ms(&ms) || ms < last_ms) {
      test_check_fail(__FILE__, __LINE__, "uptime %llu after %llu",
                      (unsigned long long)ms, (unsigned long long)last_ms);
      return CHILD_RESULT_LOST;
    }
    last_ms = ms;
    u64 sent = i * 0x9e3779b97f4a7c15ull, got = 0, len = 0;
    if (ERROR_SUCCESS != sa_ipc_send(w, &sent, sizeof(sent), NULL, 0, NULL,
                                     1000) ||
        ERROR_SUCCESS != sa_ipc_recv(r, &got, sizeof(got), &len, NULL, 0, NULL,
                                     1000) ||
        sizeof(got) != len || got != sent) {
      test_check_fail(__FILE__, __LINE__, "round %llu: channel echo broke",
                      (unsigned long long)i);
      return CHILD_RESULT_LOST;
    }
    if (getpid() != me) {
      test_check_fail(__FILE__, __LINE__, "getpid changed");
      return CHILD_RESULT_LOST;
    }
    if (0 == i % 1000) {
      msleep(1);
    }
  }
  return storm_count > 0 ? CHILD_OK : CHILD_NEVER_DELIVERED;
}

TEST_CASE(stress_signal_storm_against_syscalls, 60000, 0) {
  struct ready ready;
  ready_init(&ready);
  int child = test_spawn(syscalls_under_storm, &ready);
  REQUIRE(ready_wait(&ready, 10000));
  u64 deadline = test_now_ns() + 50000000000ull * (test_stressing() ? 4 : 1);
  u8 code = 0;
  int signo = SIGTERM;
  u64 sent = 0;
  for (;;) {
    if (ERROR_SUCCESS == waitod_nohang(child, &code, NULL)) {
      close(child);
      break;
    }
    if (test_now_ns() > deadline) {
      code = (u8)kill_and_reap(child, 5000);
      CHECK_MSG(false, "storm target never finished");
      break;
    }
    CHECK_OK(sa_signal_send(child, signo));
    sent++;
    signo = SIGTERM == signo ? SIGINT : SIGTERM;
    if (0 == sent % 8) {
      msleep(1);
    }
  }
  CHECK_EQ(code, CHILD_OK);
  test_note("%llu signals sent", (unsigned long long)sent);
  ready_close(&ready);
}

TEST_CASE(stress_short_lived_execs, 60000, 0) {
  u64 rounds = test_scale(20);
  for (u64 i = 0; i < rounds; i++) {
    char word[32];
    snprintf(word, sizeof(word), "run-%llu", (unsigned long long)i);
    char *argv[] = {"/bin/echo", word, NULL};
    struct capture c;
    REQUIRE(capture_exec(argv, &c));
    char want[40];
    snprintf(want, sizeof(want), "%s\n", word);
    CHECK_EQ(c.code, 0);
    CHECK_STR_EQ(c.data, want);
    capture_free(&c);
    if (test_failures()) {
      break;
    }
  }
}

static int exec_true(void *arg) {
  char *argv[] = {"/bin/true", NULL};
  execv(argv[0], argv);
  return CHILD_EXEC_RETURNED;
}

STRESS_TEST(stress_kill_during_exec) {
  u64 rounds = test_scale(10);
  u64 seed = test_seed();
  for (u64 i = 0; i < rounds; i++) {
    int child = test_spawn(exec_true, NULL);
    u64 delay_us = test_rand(&seed) % 40000;
    u64 until = test_now_ns() + delay_us * 1000;
    while (test_now_ns() < until) {
    }
    int code = kill_and_reap(child, 10000);
    CHECK_MSG(0 == code || TASK_KILL_EXIT_CODE == code,
              "round %llu: exit %d after %lluus", (unsigned long long)i, code,
              (unsigned long long)delay_us);
    if (test_failures()) {
      break;
    }
  }
}

#define STORM_VICTIMS 32

static int storm_victim(void *arg) {
  storm_count = 0;
  if (SIG_ERR == signal(SIGTERM, storm_handler)) {
    return CHILD_NO_HANDLER;
  }
  for (;;) {
    u64 ms;
    UNUSED(sa_uptime_ms(&ms));
  }
  return 0;
}

STRESS_TEST(stress_signal_then_kill_a_crowd) {
  int victims[STORM_VICTIMS];
  for (int i = 0; i < STORM_VICTIMS; i++) {
    victims[i] = test_spawn(storm_victim, NULL);
  }
  u64 rounds = test_scale(20);
  for (u64 n = 0; n < rounds; n++) {
    for (int i = 0; i < STORM_VICTIMS; i++) {
      CHECK_OK(sa_signal_send(victims[i], SIGTERM));
    }
  }
  for (int i = 0; i < STORM_VICTIMS; i++) {
    CHECK_OK(sa_process_kill(victims[i]));
  }
  for (int i = 0; i < STORM_VICTIMS; i++) {
    CHECK_EQ(reap_within(victims[i], 20000), TASK_KILL_EXIT_CODE);
  }
}
