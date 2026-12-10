// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <tls.h>
#include <unistd.h>

#include "harness.h"

struct seen {
  volatile int go;
  volatile int ready;
  void *stack_page;
  void *tls_page;
};

static void *page_of(void *p) {
  return (void *)((uptr)p & ~(uptr)0xFFF);
}

static void record(struct seen *s) {
  int here = 0;
  s->stack_page = page_of(&here);
  s->tls_page = page_of(tls_self()->mapping);
}

static bool mapped(void *page) {
  return ERROR_SUCCESS == sa_mprotect(page, 0x1000, PROT_READ | PROT_WRITE);
}

static bool wait_unmapped(void *page, u64 timeout_ms) {
  u64 deadline = test_now_ns() + timeout_ms * 1000000ull;
  while (mapped(page)) {
    if (test_now_ns() > deadline) {
      return false;
    }
    usleep(1000);
  }
  return true;
}

static void *ret_arg(void *arg) {
  return arg;
}

TEST(join_returns_value) {
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, ret_arg, (void *)0x1234), 0);
  void *rv = NULL;
  CHECK_EQ(pthread_join(t, &rv), 0);
  CHECK_EQ((u64)rv, 0x1234);
}

static void nested_exit(void) {
  pthread_exit((void *)42);
}

static void *exit_from_nested(void *arg) {
  (void)arg;
  nested_exit();
  return NULL;
}

TEST(pthread_exit_value) {
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, exit_from_nested, NULL), 0);
  void *rv = NULL;
  CHECK_EQ(pthread_join(t, &rv), 0);
  CHECK_EQ((u64)rv, 42);
}

TEST(join_null_retval) {
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, ret_arg, NULL), 0);
  CHECK_EQ(pthread_join(t, NULL), 0);
}

static void *wait_for_go(void *arg) {
  struct seen *s = arg;
  record(s);
  s->ready = 1;
  while (!s->go) {
    usleep(1000);
  }
  return NULL;
}

TEST(detach_running_frees_itself) {
  static struct seen s;
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, wait_for_go, &s), 0);
  int od = t->od;
  while (!s.ready) {
    usleep(1000);
  }
  CHECK(mapped(s.stack_page));
  CHECK(mapped(s.tls_page));
  CHECK_EQ(pthread_detach(t), 0);
  s.go = 1;
  CHECK_MSG(wait_unmapped(s.stack_page, 5000), "stack still mapped");
  CHECK_MSG(!mapped(s.tls_page), "TLS still mapped");

  // Its od was closed before the stack went, so the next thread reuses it.
  static struct seen s2;
  s2.go = 1;
  pthread_t t2;
  REQUIRE_EQ(pthread_create(&t2, NULL, wait_for_go, &s2), 0);
  CHECK_EQ(t2->od, od);
  CHECK_EQ(pthread_join(t2, NULL), 0);
}

static void *record_and_return(void *arg) {
  struct seen *s = arg;
  record(s);
  s->ready = 1;
  return NULL;
}

TEST(detach_after_exit_frees_at_once) {
  static struct seen s;
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, record_and_return, &s), 0);
  while (!s.ready) {
    usleep(1000);
  }
  usleep(20000);
  CHECK_EQ(pthread_detach(t), 0);
  CHECK(!mapped(s.stack_page));
  CHECK(!mapped(s.tls_page));
}

static void *detach_self(void *arg) {
  pthread_detach(pthread_self());
  return record_and_return(arg);
}

TEST(detach_self) {
  static struct seen s;
  pthread_t t;
  REQUIRE_EQ(pthread_create(&t, NULL, detach_self, &s), 0);
  while (!s.ready) {
    usleep(1000);
  }
  CHECK_MSG(wait_unmapped(s.stack_page, 5000), "stack still mapped");
  CHECK(!mapped(s.tls_page));
}

TEST(create_detached) {
  pthread_attr_t attr;
  REQUIRE_EQ(pthread_attr_init(&attr), 0);
  CHECK_EQ(pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED), 0);
  int state = -1;
  CHECK_EQ(pthread_attr_getdetachstate(&attr, &state), 0);
  CHECK_EQ(state, PTHREAD_CREATE_DETACHED);
  CHECK_EQ(pthread_attr_setdetachstate(&attr, 77), EINVAL);

  u64 rounds = test_scale(200);
  for (u64 i = 0; i < rounds; i++) {
    static struct seen s;
    s.ready = 0;
    pthread_t t;
    REQUIRE_EQ(pthread_create(&t, &attr, record_and_return, &s), 0);
    while (!s.ready) {
      usleep(100);
    }
    REQUIRE(wait_unmapped(s.stack_page, 5000));
    CHECK(!mapped(s.tls_page));
  }
  CHECK_EQ(pthread_attr_destroy(&attr), 0);
}

static int sleeper_exit(void *arg) {
  (void)arg;
  usleep(50000);
  syscall(SYS_EXIT, 33, 0, 0, 0, 0);
  return 0;
}

static void *sleeper(void *arg) {
  sleeper_exit(arg);
  return NULL;
}

static int main_exits_first(void *arg) {
  (void)arg;
  pthread_t t;
  if (0 != pthread_create(&t, NULL, sleeper, NULL)) {
    return 1;
  }
  pthread_exit(NULL);
}

TEST(main_pthread_exit_keeps_process) {
  int p = test_spawn(main_exits_first, NULL);
  CHECK_EQ(test_wait(p, 5000), 33);
}


