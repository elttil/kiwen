// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pthread.h>
#include <sathread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"
#include "thread.h"

#define SEEN_MAX 64
static __thread u64 who;
static u64 seen[SEEN_MAX];
static u32 seen_count;
static u32 term_count;

static void record(int sig) {
  u32 i = __atomic_fetch_add(&seen_count, 1, __ATOMIC_ACQ_REL);
  if (i < SEEN_MAX) {
    seen[i] = who;
  }
}

static void count_term(int sig) {
  __atomic_fetch_add(&term_count, 1, __ATOMIC_ACQ_REL);
}

static u32 stop;
static u32 started;

static int spin_as_fn(void *arg) {
  who = (u64)arg;
  __atomic_fetch_add(&started, 1, __ATOMIC_ACQ_REL);
  while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
  }
  return 0;
}

TEST(thread_signal_reaches_only_its_thread) {
  signal(SIGHUP, record);
  who = 1;
  struct thread a, b;
  REQUIRE_OK(thread_create(&a, spin_as_fn, (void *)0xA));
  REQUIRE_OK(thread_create(&b, spin_as_fn, (void *)0xB));
  CHECK(await_u32(&started, 2, 5000));
  CHECK_OK(sa_signal_send(b.od, SIGHUP));
  CHECK(await_u32(&seen_count, 1, 5000));
  CHECK_OK(sa_signal_send(a.od, SIGHUP));
  CHECK(await_u32(&seen_count, 2, 5000));
  msleep(30);
  CHECK_EQ(seen_count, 2);
  CHECK_EQ(seen[0], 0xB);
  CHECK_EQ(seen[1], 0xA);
  __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
  CHECK_OK(thread_join(&a, NULL));
  CHECK_OK(thread_join(&b, NULL));
}

static u32 park_word;

static int park_until_set_fn(void *arg) {
  while (0 == __atomic_load_n(&park_word, __ATOMIC_ACQUIRE)) {
    UNUSED(futex_wait(&park_word, 0, NULL));
  }
  return 0;
}

static int process_signal_child(void *arg) {
  int ready = ((int *)arg)[0];
  int look = ((int *)arg)[1];
  signal(SIGTERM, count_term);
  static struct thread t[3];
  for (int i = 0; i < 3; i++) {
    if (ERROR_SUCCESS != thread_create(&t[i], park_until_set_fn, NULL)) {
      return 3;
    }
  }
  u64 v = 1;
  UNUSED(sa_ipc_send(ready, &v, sizeof(v), NULL, 0, NULL, 5000));
  err_t e;
  while (ERROR_RESTART ==
         (e = sa_ipc_recv(look, &v, sizeof(v), NULL, NULL, 0, NULL, 10000))) {
  }
  msleep(50);
  u32 n = __atomic_load_n(&term_count, __ATOMIC_ACQUIRE);
  __atomic_store_n(&park_word, 1, __ATOMIC_RELEASE);
  futex_wake_n(&park_word, (u64)-1);
  for (int i = 0; i < 3; i++) {
    UNUSED(thread_join(&t[i], NULL));
  }
  if (ERROR_SUCCESS != e) {
    return 4;
  }
  return 1 == n ? 0 : 10 + (int)n;
}

TEST(process_signal_taken_exactly_once) {
  int ready_r, ready_w, look_r, look_w;
  REQUIRE_OK(sa_channel(&ready_r, &ready_w));
  REQUIRE_OK(sa_channel(&look_r, &look_w));
  int ods[2] = {ready_w, look_r};
  int child = test_spawn(process_signal_child, ods);
  u64 v;
  CHECK_OK(sa_ipc_recv(ready_r, &v, sizeof(v), NULL, NULL, 0, NULL, 10000));
  msleep(30);
  CHECK_OK(sa_signal_send(child, SIGTERM));
  msleep(30);
  CHECK_OK(sa_ipc_send(look_w, &v, sizeof(v), NULL, 0, NULL, 5000));
  CHECK_EQ(reap_within(child, 10000), 0);
  close(ready_r);
  close(ready_w);
  close(look_r);
  close(look_w);
}

struct interrupted {
  u32 parked;
  u32 word;
  err_t result;
  struct timespec left;
};

static int interrupted_fn(void *arg) {
  struct interrupted *in = arg;
  who = 0xC;
  in->left = (struct timespec){.tv_sec = 20};
  __atomic_store_n(&in->parked, 1, __ATOMIC_RELEASE);
  in->result = futex_wait(&in->word, 0, &in->left);
  return 0;
}

TEST(signal_interrupts_futex_wait) {
  signal(SIGHUP, record);
  static struct interrupted in;
  struct thread t;
  REQUIRE_OK(thread_create(&t, interrupted_fn, &in));
  CHECK(await_u32(&in.parked, 1, 5000));
  // A send that lands before the wait is taken at once; a later one ends it.
  for (int i = 0; i < 100; i++) {
    CHECK_OK(sa_signal_send(t.od, SIGHUP));
    if (ERROR_SUCCESS == waitod_nohang(t.od, NULL, NULL)) {
      break;
    }
    msleep(50);
    if (ERROR_SUCCESS == waitod_nohang(t.od, NULL, NULL)) {
      break;
    }
  }
  CHECK_OK(thread_join(&t, NULL));
  CHECK_ERR(in.result, ERROR_RESTART);
  CHECK_LT(in.left.tv_sec, 20);
  CHECK_GE(in.left.tv_sec, 10);
  CHECK_GE(seen_count, 1);
  for (u32 i = 0; i < seen_count && i < SEEN_MAX; i++) {
    CHECK_EQ(seen[i], 0xC);
  }
}

static int timed_park_fn(void *arg) {
  struct interrupted *in = arg;
  __atomic_store_n(&in->parked, 1, __ATOMIC_RELEASE);
  in->result = futex_wait(&in->word, 0, FUTEX_MS(300));
  return 0;
}

static void unhandled_round(void) {
  static struct interrupted in;
  in.parked = 0;
  in.result = 0;
  struct thread t;
  REQUIRE_OK(thread_create(&t, timed_park_fn, &in));
  CHECK(await_u32(&in.parked, 1, 5000));
  msleep(30);
  CHECK_OK(sa_signal_send(t.od, SIGHUP));
  CHECK_OK(thread_join(&t, NULL));
  CHECK_ERR(in.result, ERROR_TIMEOUT);
}

TEST(unhandled_signal_is_ignored) {
  unhandled_round();
  signal(SIGTERM, count_term);
  unhandled_round();
  CHECK_EQ(term_count, 0);
}

static int quick_fn(void *arg) {
  return 8;
}

TEST(signal_to_an_exited_thread_is_harmless) {
  signal(SIGHUP, record);
  struct thread t;
  REQUIRE_OK(thread_create(&t, quick_fn, NULL));
  while (ERROR_WAITOD_WOULD_BLOCK == waitod_nohang(t.od, NULL, NULL)) {
    thread_yield();
  }
  msleep(20);
  CHECK_OK(sa_signal_send(t.od, SIGHUP));
  CHECK_OK(sa_signal_send(t.od, 0));
  int od;
  CHECK_ERR(sa_process_from_pid(t.od, getpid(), &od), ERROR_NOT_A_PROCESS);
  CHECK_ERR(sa_signal_send(t.od, 32), ERROR_INVALID_ARGUMENT);
  msleep(30);
  CHECK_EQ(seen_count, 0);
  u8 code = 0;
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, 8);
}

static struct thread inheritor;
static err_t inheritor_created;
static u32 inheritor_running;

static int inheritor_fn(void *arg) {
  who = 0xE;
  __atomic_store_n(&inheritor_running, 1, __ATOMIC_RELEASE);
  while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
  }
  return 0;
}

static void create_from_handler(int sig) {
  inheritor_created = thread_create(&inheritor, inheritor_fn, NULL);
  record(sig);
}

static u32 handled_term_by;

static void term_records_who(int sig) {
  __atomic_store_n(&handled_term_by, (u32)who, __ATOMIC_RELEASE);
}

TEST(new_thread_inherits_blocked_mask) {
  signal(SIGHUP, create_from_handler);
  signal(SIGTERM, term_records_who);
  inheritor_created = ERROR_GENERIC_TODO;
  struct thread a;
  REQUIRE_OK(thread_create(&a, spin_as_fn, (void *)0xA));
  CHECK(await_u32(&started, 1, 5000));
  CHECK_OK(sa_signal_send(a.od, SIGHUP));
  CHECK(await_u32(&seen_count, 1, 5000));
  REQUIRE_OK(inheritor_created);
  CHECK(await_u32(&inheritor_running, 1, 5000));
  CHECK_OK(sa_signal_send(inheritor.od, SIGHUP));
  CHECK_OK(sa_signal_send(inheritor.od, SIGTERM));
  CHECK(await_u32(&handled_term_by, 0xE, 5000));
  msleep(50);
  CHECK_EQ(seen_count, 1);
  CHECK_EQ(seen[0], 0xA);
  __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
  CHECK_OK(thread_join(&a, NULL));
  CHECK_OK(thread_join(&inheritor, NULL));
}

static u32 wait_restarts;

static void term_releases(int sig) {
  __atomic_fetch_add(&term_count, 1, __ATOMIC_ACQ_REL);
  __atomic_store_n(&park_word, 1, __ATOMIC_RELEASE);
  futex_wake_n(&park_word, (u64)-1);
}

static int park_counting_restarts_fn(void *arg) {
  while (0 == __atomic_load_n(&park_word, __ATOMIC_ACQUIRE)) {
    if (ERROR_RESTART == futex_wait(&park_word, 0, NULL)) {
      __atomic_fetch_add(&wait_restarts, 1, __ATOMIC_ACQ_REL);
    }
  }
  return 0;
}

static int one_wait_child(void *arg) {
  int ready = *(int *)arg;
  signal(SIGTERM, term_releases);
  static struct thread t[3];
  for (int i = 0; i < 3; i++) {
    if (ERROR_SUCCESS !=
        thread_create(&t[i], park_counting_restarts_fn, NULL)) {
      return 3;
    }
  }
  u64 v = 1;
  UNUSED(sa_ipc_send(ready, &v, sizeof(v), NULL, 0, NULL, 5000));
  park_counting_restarts_fn(NULL);
  for (int i = 0; i < 3; i++) {
    UNUSED(thread_join(&t[i], NULL));
  }
  return (int)(10 * term_count + wait_restarts);
}

// Every thread is parked and eligible; the one that takes the signal is the
// only one whose wait ends early.
TEST(process_signal_ends_one_wait) {
  int ready_r, ready_w;
  REQUIRE_OK(sa_channel(&ready_r, &ready_w));
  int child = test_spawn(one_wait_child, &ready_w);
  u64 v;
  CHECK_OK(sa_ipc_recv(ready_r, &v, sizeof(v), NULL, NULL, 0, NULL, 10000));
  msleep(50);
  CHECK_OK(sa_signal_send(child, SIGTERM));
  CHECK_EQ(reap_within(child, 10000), 11);
  close(ready_r);
  close(ready_w);
}

TEST(od_self_is_taken_before_the_send_returns) {
  signal(SIGHUP, record);
  who = 0x5E1F;
  CHECK_OK(sa_signal_send(OD_SELF, SIGHUP));
  CHECK_EQ(seen_count, 1);
  CHECK_EQ(raise(SIGHUP), 0);
  CHECK_EQ(seen_count, 2);
  CHECK_EQ(seen[0], 0x5E1F);
  CHECK_EQ(seen[1], 0x5E1F);
  CHECK_ERR(sa_signal_send(-1, SIGHUP), ERROR_INVALID_OD);
  CHECK_EQ(seen_count, 2);
}

static int self_interrupt_child(void *arg) {
  UNUSED(sa_signal_send(OD_SELF, SIGINT));
  return 0;
}

TEST(od_self_takes_the_default_action) {
  CHECK_EQ(reap_within(test_spawn(self_interrupt_child, NULL), 10000), 130);
}

static int signal_od_fn(void *arg) {
  who = 0xB;
  return (int)sa_signal_send(*(int *)arg, SIGHUP);
}

static int own_tid_fn(void *arg) {
  int od;
  u64 tid;
  if (ERROR_SUCCESS != sa_thread_self(&od, &tid)) {
    return 1;
  }
  *(u64 *)arg = tid;
  return 0;
}

TEST(thread_self_names_the_calling_thread) {
  signal(SIGHUP, record);
  who = 0x1;
  int main_od, again_od;
  u64 main_tid, again_tid;
  REQUIRE_OK(sa_thread_self(&main_od, &main_tid));
  REQUIRE_OK(sa_thread_self(&again_od, &again_tid));
  CHECK_NE(main_od, again_od);
  CHECK_EQ(main_tid, (u64)getpid());
  CHECK_EQ(again_tid, main_tid);

  struct thread t;
  REQUIRE_OK(thread_create(&t, signal_od_fn, &again_od));
  CHECK(await_u32(&seen_count, 1, 5000));
  u8 code = 0;
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, ERROR_SUCCESS);
  CHECK_EQ(seen[0], 0x1);

  u64 seen_tid = 0;
  REQUIRE_OK(thread_create(&t, own_tid_fn, &seen_tid));
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, 0);
  CHECK_EQ(seen_tid, t.tid);
  close(main_od);
  close(again_od);
}

static pthread_t kill_target;

static void *pthread_kill_fn(void *arg) {
  return (void *)(u64)pthread_kill(kill_target, SIGHUP);
}

TEST(pthread_kill_reaches_the_main_thread) {
  signal(SIGHUP, record);
  who = 0x3;
  kill_target = pthread_self();
  CHECK_NE(kill_target->od, -1);
  CHECK_EQ(kill_target->tid, (u64)getpid());
  pthread_t t;
  REQUIRE(0 == pthread_create(&t, NULL, pthread_kill_fn, NULL));
  CHECK(await_u32(&seen_count, 1, 5000));
  void *rc = (void *)1;
  CHECK_EQ(pthread_join(t, &rc), 0);
  CHECK_EQ((u64)rc, 0);
  CHECK_EQ(seen[0], 0x3);
  CHECK_EQ(pthread_kill(pthread_self(), SIGHUP), 0);
  CHECK_EQ(seen_count, 2);
  CHECK_EQ(pthread_kill(pthread_self(), 0), 0);
}

static int forked_pthread_child(void *arg) {
  pthread_t self = pthread_self();
  return (self->tid == (u64)getpid() && self->od != -1) ? 0 : 1;
}

TEST(fork_child_gets_its_own_pthread_handle) {
  REQUIRE(-1 != pthread_self()->od);
  CHECK_EQ(reap_within(test_spawn(forked_pthread_child, NULL), 10000), 0);
}
