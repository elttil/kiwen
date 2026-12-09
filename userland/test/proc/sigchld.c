// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/uptime.h>
#include <sys/wait.h>
#include <unistd.h>

#include "harness.h"
#include "proc.h"

static volatile int chld_count;
static volatile int wrong_signo;
static volatile int reap_od;
static volatile err_t reap_error;
static volatile int reaped_code;
static volatile int poke_writer;

// The first delivery reaps reap_od, so the child must be reapable by then.
static void chld_handler(int signo) {
  if (SIGCHLD != signo) {
    wrong_signo = signo;
  }
  if (0 == chld_count && -1 != reap_od) {
    u8 code = 0;
    reap_error = waitod_nohang(reap_od, &code, NULL);
    if (ERROR_SUCCESS == reap_error) {
      reaped_code = code;
    }
  }
  if (-1 != poke_writer) {
    char byte = 1;
    UNUSED(sa_ipc_send(poke_writer, &byte, 1, NULL, 0, NULL, 1000));
  }
  chld_count++;
}

static void reset(void) {
  chld_count = 0;
  wrong_signo = 0;
  reap_od = -1;
  reap_error = ERROR_SUCCESS;
  reaped_code = -1;
  poke_writer = -1;
}

static void install_chld(void) {
  reset();
  REQUIRE(SIG_ERR != signal(SIGCHLD, chld_handler));
}

static bool wait_for_chld(u64 timeout_ms) {
  u64 start = uptime_ms();
  while (0 == chld_count && uptime_ms() - start < timeout_ms) {
    msleep(1);
  }
  return 0 != chld_count;
}

static int fork_child(int (*body)(void *), void *arg) {
  int od = -1;
  pid_t pid = fork_handle(&od);
  if (0 == pid) {
    _exit(body(arg));
  }
  REQUIRE(-1 != pid);
  return od;
}

static void check_reaped_by_handler(int child, int want) {
  CHECK_EQ(wrong_signo, 0);
  CHECK_ERR(reap_error, ERROR_SUCCESS);
  CHECK_EQ(reaped_code, want);
  if (-1 == reaped_code) {
    CHECK_GE(kill_and_reap(child, 5000), 0);
  } else {
    close(child);
  }
}

struct pair {
  struct ready go;
  struct ready done;
};

static int exit_when_told(void *arg) {
  struct pair *p = arg;
  return ready_wait(&p->go, 10000) ? 5 : CHILD_WAIT_FAILED;
}

static int sent_on_exit(void *arg) {
  install_chld();
  struct pair p;
  ready_init(&p.go);
  int child = fork_child(exit_when_told, &p);
  reap_od = child;
  ready_signal(&p.go);
  CHECK(wait_for_chld(5000));
  check_reaped_by_handler(child, 5);
  ready_close(&p.go);
  return CHILD_OK;
}

TEST(sigchld_sent_when_child_exits) {
  CHECK_EQ(test_wait(test_spawn(sent_on_exit, NULL), 15000), CHILD_OK);
}

static int park(void *arg) {
  for (;;) {
    msleep(1000);
  }
  return 0;
}

static int sent_on_kill(void *arg) {
  install_chld();
  int child = fork_child(park, NULL);
  reap_od = child;
  msleep(50);
  CHECK_EQ(chld_count, 0);
  CHECK_OK(sa_process_kill(child));
  CHECK(wait_for_chld(5000));
  check_reaped_by_handler(child, TASK_KILL_EXIT_CODE);
  return CHILD_OK;
}

TEST(sigchld_sent_when_child_is_killed) {
  CHECK_EQ(test_wait(test_spawn(sent_on_kill, NULL), 15000), CHILD_OK);
}

static void *sleep_forever(void *arg) {
  for (;;) {
    msleep(1000);
  }
  return NULL;
}

static int threads_then_exit(void *arg) {
  struct pair *p = arg;
  for (int i = 0; i < 3; i++) {
    pthread_t t;
    if (0 != pthread_create(&t, NULL, sleep_forever, NULL)) {
      return CHILD_WAIT_FAILED;
    }
  }
  if (!ready_wait(&p->go, 10000)) {
    return CHILD_WAIT_FAILED;
  }
  exit(9);
}

// exit() with threads still running: the signal must wait for the last one.
static int multithreaded_exit(void *arg) {
  install_chld();
  struct pair p;
  ready_init(&p.go);
  int child = fork_child(threads_then_exit, &p);
  reap_od = child;
  msleep(100);
  ready_signal(&p.go);
  CHECK(wait_for_chld(5000));
  check_reaped_by_handler(child, 9);
  ready_close(&p.go);
  return CHILD_OK;
}

TEST(sigchld_multithreaded_child_reapable_when_signalled) {
  CHECK_EQ(test_wait(test_spawn(multithreaded_exit, NULL), 15000), CHILD_OK);
}

static void *return_at_once(void *arg) {
  return NULL;
}

static int threads_come_and_go(void *arg) {
  struct pair *p = arg;
  pthread_t t[4];
  for (int i = 0; i < 4; i++) {
    if (0 != pthread_create(&t[i], NULL, return_at_once, NULL)) {
      return CHILD_WAIT_FAILED;
    }
  }
  for (int i = 0; i < 4; i++) {
    pthread_join(t[i], NULL);
  }
  ready_signal(&p->done);
  return ready_wait(&p->go, 10000) ? 0 : CHILD_WAIT_FAILED;
}

static int grandchild_exits(void *arg) {
  struct pair *p = arg;
  int grandchild = -1;
  pid_t pid = fork_handle(&grandchild);
  if (-1 == pid) {
    return CHILD_WAIT_FAILED;
  }
  if (0 == pid) {
    _exit(1);
  }
  u8 code = 0;
  if (ERROR_SUCCESS != waitod(grandchild, &code, NULL) || 1 != code) {
    return CHILD_WAIT_FAILED;
  }
  close(grandchild);
  ready_signal(&p->done);
  return ready_wait(&p->go, 10000) ? 0 : CHILD_WAIT_FAILED;
}

// `body` does something that must not signal its parent, reports done, and
// exits 0 once told to.
static int quiet_until_child_exits(void *arg) {
  int (*body)(void *) = (int (*)(void *))arg;
  install_chld();
  struct pair p;
  ready_init(&p.go);
  ready_init(&p.done);
  int child = fork_child(body, &p);
  CHECK(ready_wait(&p.done, 10000));
  msleep(200);
  CHECK_EQ(chld_count, 0);
  reap_od = child;
  ready_signal(&p.go);
  CHECK(wait_for_chld(5000));
  check_reaped_by_handler(child, 0);
  ready_close(&p.go);
  ready_close(&p.done);
  return CHILD_OK;
}

TEST(sigchld_not_sent_for_thread_exit) {
  CHECK_EQ(test_wait(
               test_spawn(quiet_until_child_exits, (void *)threads_come_and_go),
               15000),
           CHILD_OK);
}

TEST(sigchld_not_sent_to_grandparent) {
  CHECK_EQ(
      test_wait(test_spawn(quiet_until_child_exits, (void *)grandchild_exits),
                15000),
      CHILD_OK);
}

static int wakes_blocked_recv(void *arg) {
  install_chld();
  int reader, writer;
  REQUIRE_OK(sa_channel(&reader, &writer));
  poke_writer = writer;
  struct pair p;
  ready_init(&p.go);
  int child = fork_child(exit_when_told, &p);
  reap_od = child;
  ready_signal(&p.go);
  char buf[16];
  u64 len = 0;
  CHECK_OK(sa_ipc_recv(reader, buf, sizeof(buf), &len, NULL, 0, NULL, 5000));
  CHECK_EQ(len, 1);
  CHECK_GE(chld_count, 1);
  check_reaped_by_handler(child, 5);
  poke_writer = -1;
  close(reader);
  close(writer);
  ready_close(&p.go);
  return CHILD_OK;
}

TEST(sigchld_interrupts_blocked_recv) {
  CHECK_EQ(test_wait(test_spawn(wakes_blocked_recv, NULL), 15000), CHILD_OK);
}

#define INERT_SLEEP_MS 600
#define INERT_SLACK_MS 150

static int unhandled_is_inert(void *arg) {
  struct pair p;
  ready_init(&p.go);
  int child = fork_child(exit_when_told, &p);
  ready_signal(&p.go);
  u64 started = uptime_ms();
  msleep(INERT_SLEEP_MS);
  u64 elapsed = uptime_ms() - started;
  CHECK_MSG(elapsed + INERT_SLACK_MS >= INERT_SLEEP_MS,
            "slept %llums of %d: cut short", (unsigned long long)elapsed,
            INERT_SLEEP_MS);
  CHECK_EQ(reap_within(child, 5000), 5);
  ready_close(&p.go);
  return CHILD_OK;
}

TEST_CASE(sigchld_unhandled_is_inert, 0, TEST_NO_STRESS) {
  CHECK_EQ(test_wait(test_spawn(unhandled_is_inert, NULL), 15000), CHILD_OK);
}
