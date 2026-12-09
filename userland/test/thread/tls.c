// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"
#include "thread.h"

static __thread u32 tls_counter = 41;
static __thread u64 tls_zeroed;
// Not static, and written, so the compiler keeps all of it.
__thread u8 tls_big[2048] = {7};
static __thread _Alignas(64) u8 tls_aligned[64] = {1, 2, 3};

static bool template_intact(void) {
  return 41 == tls_counter && 0 == tls_zeroed && 7 == tls_big[0] &&
         0 == tls_big[1] && 0 == tls_big[2047] && 1 == tls_aligned[0] &&
         3 == tls_aligned[2] && 0 == tls_aligned[63];
}

TEST(first_thread_initialised_from_template) {
  CHECK(template_intact());
  struct tls_tcb *mine = tls_self();
  CHECK(mine && mine == mine->self);
  CHECK_EQ(fs_read(0), (u64)mine);
  CHECK_EQ((u64)&tls_aligned % 64, 0);
  CHECK_LT((u64)&tls_counter, (u64)mine);
}

struct tls_report {
  u64 index;
  u32 started_from_template;
  u32 bad;
  u64 self;
  u64 fs0;
  u64 aligned_at;
};

static u64 tls_rounds;

static int tls_fn(void *arg) {
  struct tls_report *r = arg;
  u64 me = r->index + 1;
  r->started_from_template = template_intact();
  r->self = (u64)tls_self();
  r->fs0 = fs_read(0);
  r->aligned_at = (u64)&tls_aligned[0];
  tls_big[2047] = (u8)me;
  tls_aligned[63] = (u8)me;
  for (u64 i = 0; i < tls_rounds; i++) {
    tls_counter++;
    tls_zeroed += me;
    if (0 == i % 1024) {
      thread_yield();
    }
  }
  if (41 + tls_rounds != tls_counter || tls_rounds * me != tls_zeroed ||
      (u8)me != tls_big[2047] || (u8)me != tls_aligned[63]) {
    r->bad = 1;
  }
  return 0;
}

TEST(threads_get_their_own_copies) {
  enum { N = 4 };
  tls_rounds = test_scale(100000);
  tls_counter = 5;
  static struct thread t[N];
  static struct tls_report reports[N];
  for (int i = 0; i < N; i++) {
    reports[i].index = (u64)i;
    REQUIRE_OK(thread_create(&t[i], tls_fn, &reports[i]));
  }
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  for (int i = 0; i < N; i++) {
    CHECK_MSG(reports[i].started_from_template,
              "thread %d did not start from the template", i);
    CHECK_EQ(reports[i].bad, 0);
    CHECK_EQ(reports[i].self, reports[i].fs0);
    CHECK_EQ(reports[i].aligned_at % 64, 0);
    CHECK_NE(reports[i].self, (u64)tls_self());
    for (int j = 0; j < i; j++) {
      CHECK_NE(reports[i].self, reports[j].self);
    }
  }
  CHECK_EQ(tls_counter, 5);
  CHECK_EQ(tls_zeroed, 0);
  CHECK_EQ(tls_big[2047], 0);
  CHECK_EQ(tls_aligned[63], 0);
}

TEST(tls_create_is_always_fresh) {
  for (u64 i = 0; i < test_scale(200); i++) {
    struct tls_tcb *tcb = NULL;
    REQUIRE_OK(tls_create(&tcb));
    REQUIRE(tcb == tcb->self);
    REQUIRE(NULL != tcb->mapping);
    REQUIRE_EQ((u64)tcb % 64, 0);
    u32 *counter = (u32 *)((u8 *)tcb - ((u8 *)tls_self() - (u8 *)&tls_counter));
    REQUIRE_EQ(*counter, 41);
    *counter = 0;
    tls_destroy(tcb);
  }
}

struct errno_seen {
  int value;
  int *address;
};

static int errno_fn(void *arg) {
  struct errno_seen *seen = arg;
  seen->value = errno;
  seen->address = &errno;
  errno = 1234;
  return 0;
}

TEST(errno_per_thread) {
  errno = 77;
  static struct errno_seen seen;
  struct thread t;
  REQUIRE_OK(thread_create(&t, errno_fn, &seen));
  CHECK_OK(thread_join(&t, NULL));
  if (seen.address == &errno) {
    test_skip("errno is one process-wide global");
  }
  CHECK_EQ(errno, 77);
  CHECK_EQ(seen.value, 0);
}

TEST(fsbase_set_and_refused) {
  struct tls_tcb *saved = tls_self();
  static u64 block[4] = {0x1111, 0x2222, 0, 0};
  CHECK_OK(syscall(SYS_SET_FSBASE, (u64)block, 0, 0, 0, 0));
  CHECK_EQ(fs_read(0), 0x1111);
  CHECK_EQ(fs_read(8), 0x2222);
  const u64 bad[] = {0x0000800000000000ULL, 0xffff800000000000ULL,
                     0xffffffff80000000ULL, (u64)-1};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    CHECK_ERR(syscall(SYS_SET_FSBASE, bad[i], 0, 0, 0, 0),
              ERROR_INVALID_ARGUMENT);
    CHECK_EQ(fs_read(0), 0x1111);
  }
  thread_yield();
  msleep(5);
  CHECK_EQ(fs_read(8), 0x2222);
  CHECK_OK(syscall(SYS_SET_FSBASE, (u64)saved, 0, 0, 0, 0));
  CHECK(tls_self() == saved);
  CHECK(template_intact());
}

struct fs_switch {
  u64 block[2];
  u32 ok;
};

static int set_own_fsbase_fn(void *arg) {
  struct fs_switch *s = arg;
  s->block[0] = (u64)s->block;
  s->block[1] = 0x3333;
  if (ERROR_SUCCESS != syscall(SYS_SET_FSBASE, (u64)s->block, 0, 0, 0, 0)) {
    return 1;
  }
  for (int i = 0; i < 200; i++) {
    if (0x3333 != fs_read(8)) {
      return 2;
    }
    thread_yield();
  }
  return 0;
}

TEST(fsbase_change_stays_in_its_thread) {
  static struct fs_switch s;
  struct tls_tcb *mine = tls_self();
  struct thread t;
  REQUIRE_OK(thread_create(&t, set_own_fsbase_fn, &s));
  for (int i = 0; i < 200; i++) {
    CHECK_EQ(fs_read(0), (u64)mine);
    thread_yield();
  }
  u8 code = 0xFF;
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, 0);
  CHECK(template_intact());
}

static int fork_tls_child(void *arg) {
  return (77 == tls_counter && 0x99 == tls_big[100] &&
          tls_self() == (struct tls_tcb *)arg)
             ? 0
             : 1;
}

TEST(fork_keeps_tls) {
  tls_counter = 77;
  tls_big[100] = 0x99;
  CHECK_EQ(reap_within(test_spawn(fork_tls_child, tls_self()), 10000), 0);
  CHECK_EQ(tls_counter, 77);
}
