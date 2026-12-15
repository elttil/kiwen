// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"
#include "thread.h"

struct fs_block {
  struct fs_block *self;
  u64 marker;
};

struct basic_seen {
  u64 arg;
  u64 fs_self;
  u64 fs_marker;
  u64 local;
};

static int basic_fn(void *arg) {
  struct basic_seen *seen = arg;
  u64 here = 0;
  seen->arg = (u64)arg;
  seen->fs_self = fs_read(0);
  seen->fs_marker = fs_read(8);
  seen->local = (u64)&here;
  return 7;
}

TEST(create_join) {
  static struct fs_block block;
  block.self = &block;
  block.marker = 0xABCD;
  static struct basic_seen seen;
  struct thread t;
  int alloc = sa_default_allocator();
  REQUIRE_OK(
      thread_create_from(&t, basic_fn, &seen, alloc, alloc, (u64)&block));
  CHECK_GE(t.od, 0);
  CHECK_NE(t.tid, 0);
  u64 stack = (u64)t.stack;
  u8 code = 0;
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, 7);
  CHECK_EQ(seen.arg, (u64)&seen);
  CHECK_EQ(seen.fs_self, (u64)&block);
  CHECK_EQ(seen.fs_marker, 0xABCD);
  CHECK_MSG(seen.local >= stack && seen.local < stack + THREAD_STACK_SIZE,
            "thread's locals at %llx, outside its stack at %llx",
            (unsigned long long)seen.local, (unsigned long long)stack);
}

#define SPIN_THREADS 8
static u64 spin_counter;
static u64 spin_mismatch;
static u64 spin_rounds;

static int spin_fn(void *arg) {
  u64 me = (u64)arg;
  for (u64 i = 0; i < spin_rounds; i++) {
    __atomic_fetch_add(&spin_counter, 1, __ATOMIC_RELAXED);
    if (fs_read(8) != me) {
      __atomic_fetch_add(&spin_mismatch, 1, __ATOMIC_RELAXED);
    }
    if (0 == i % 4096) {
      thread_yield();
    }
  }
  return (int)me;
}

TEST(spin_atomics_and_fsbase) {
  static struct thread t[SPIN_THREADS];
  static struct fs_block blocks[SPIN_THREADS];
  spin_rounds = test_scale(200000);
  int alloc = sa_default_allocator();
  for (u64 i = 0; i < SPIN_THREADS; i++) {
    blocks[i].self = &blocks[i];
    blocks[i].marker = i + 1;
    REQUIRE_OK(thread_create_from(&t[i], spin_fn, (void *)(i + 1), alloc, alloc,
                                  (u64)&blocks[i]));
  }
  for (u64 i = 0; i < SPIN_THREADS; i++) {
    u8 code = 0;
    CHECK_OK(thread_join(&t[i], &code));
    CHECK_EQ(code, i + 1);
  }
  CHECK_EQ(spin_counter, SPIN_THREADS * spin_rounds);
  CHECK_EQ(spin_mismatch, 0);
}

static int code_fn(void *arg) {
  return (int)(u64)arg;
}

TEST(codes_tids_and_pid) {
  enum { N = 16 };
  static struct thread t[N];
  for (u64 i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], code_fn, (void *)(i * 13 + 1)));
  }
  pid_t pid = getpid();
  for (int i = 0; i < N; i++) {
    CHECK_NE(t[i].tid, (u64)pid);
    for (int j = 0; j < i; j++) {
      CHECK_NE(t[i].tid, t[j].tid);
      CHECK_NE(t[i].od, t[j].od);
    }
  }
  for (int i = N - 1; i >= 0; i--) {
    u8 code = 0;
    CHECK_OK(thread_join(&t[i], &code));
    CHECK_EQ(code, (u8)(i * 13 + 1));
  }
}

static int getpid_fn(void *arg) {
  *(pid_t *)arg = getpid();
  return 0;
}

TEST(getpid_is_the_process) {
  static pid_t seen;
  struct thread t;
  REQUIRE_OK(thread_create(&t, getpid_fn, &seen));
  CHECK_OK(thread_join(&t, NULL));
  CHECK_EQ(seen, getpid());
}

static u32 gate;

static int gated_fn(void *arg) {
  while (0 == __atomic_load_n(&gate, __ATOMIC_ACQUIRE)) {
    UNUSED(futex_wait(&gate, 0, NULL));
  }
  return (int)(u64)arg;
}

static void open_gate(void) {
  __atomic_store_n(&gate, 1, __ATOMIC_RELEASE);
  futex_wake_n(&gate, (u64)-1);
}

TEST(join_twice_and_nohang) {
  gate = 0;
  struct thread t;
  REQUIRE_OK(thread_create(&t, gated_fn, (void *)33));
  u8 code = 0;
  pid_t tid = 0;
  CHECK_ERR(waitod_nohang(t.od, &code, &tid), ERROR_WAITOD_WOULD_BLOCK);
  open_gate();
  CHECK_OK(waitod(t.od, &code, &tid));
  CHECK_EQ(code, 33);
  CHECK_EQ((u64)tid, t.tid);
  code = 0;
  tid = 0;
  CHECK_OK(waitod(t.od, &code, &tid));
  CHECK_EQ(code, 33);
  CHECK_EQ((u64)tid, t.tid);
  CHECK_OK(waitod_nohang(t.od, &code, NULL));
  CHECK_OK(thread_join(&t, NULL));
}

TEST(waitod_any_does_not_reap_threads) {
  struct thread t;
  REQUIRE_OK(thread_create(&t, code_fn, (void *)5));
  u8 code = 0;
  while (ERROR_WAITOD_WOULD_BLOCK == waitod_nohang(t.od, &code, NULL)) {
    thread_yield();
  }
  pid_t pid = 0;
  CHECK_ERR(waitod_nohang(-1, &code, &pid), ERROR_NO_CHILD);
  code = 0;
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, 5);
}

static int sleepy_fn(void *arg) {
  msleep((u64)arg);
  return 4;
}

TEST(join_through_kpoll) {
  int kp = -1;
  REQUIRE_OK(sa_kpoll_create(&kp));
  struct thread t;
  REQUIRE_OK(thread_create(&t, sleepy_fn, (void *)50));
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = t.od;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  ev.identifier = 0x77;
  CHECK_OK(kpoll(kp, &ev, 1, NULL, 0));
  memset(&ev, 0, sizeof(ev));
  ev.mod = KEVENT_NOP_OD;
  size_t n = 0;
  CHECK_OK(kpoll(kp, &ev, 1, &n, 5000));
  CHECK_EQ(n, 1);
  CHECK_EQ(ev.od, t.od);
  CHECK_EQ(ev.identifier, 0x77);
  CHECK_OK(waitod_nohang(t.od, NULL, NULL));
  u8 code = 0;
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, 4);
  close(kp);
}

static u32 detached_done;

static int detached_fn(void *arg) {
  msleep(30);
  __atomic_store_n(&detached_done, 1, __ATOMIC_RELEASE);
  return 0;
}

TEST(close_handle_detaches) {
  detached_done = 0;
  struct thread t;
  REQUIRE_OK(thread_create(&t, detached_fn, NULL));
  int od = t.od;
  close(od);
  CHECK_ERR(waitod_nohang(od, NULL, NULL), ERROR_INVALID_OD);
  CHECK_ERR(sa_signal_send(od, 1), ERROR_INVALID_OD);
  CHECK(await_u32(&detached_done, 1, 5000));
}

#define MANY 64
static u32 many_arrived;

static int many_fn(void *arg) {
  __atomic_fetch_add(&many_arrived, 1, __ATOMIC_ACQ_REL);
  return gated_fn(arg);
}

TEST(many_alive_at_once) {
  static struct thread t[MANY];
  gate = 0;
  many_arrived = 0;
  for (u64 i = 0; i < MANY; i++) {
    REQUIRE_OK(thread_create(&t[i], many_fn, (void *)i));
  }
  CHECK(await_u32(&many_arrived, MANY, 10000));
  for (int i = 0; i < MANY; i++) {
    CHECK_ERR(waitod_nohang(t[i].od, NULL, NULL), ERROR_WAITOD_WOULD_BLOCK);
  }
  open_gate();
  for (u64 i = 0; i < MANY; i++) {
    u8 code = 0xFF;
    CHECK_OK(thread_join(&t[i], &code));
    CHECK_EQ(code, i);
  }
}

struct nested {
  struct thread *sibling;
  u8 sibling_code;
  err_t sibling_join;
  err_t child_create;
  err_t child_join;
  u8 child_code;
};

static int nested_fn(void *arg) {
  struct nested *n = arg;
  struct thread child;
  n->child_create = thread_create(&child, code_fn, (void *)61);
  if (ERROR_SUCCESS == n->child_create) {
    pid_t tid = 0;
    n->child_join = waitod(child.od, &n->child_code, &tid);
    close(child.od);
    thread_free(&child);
  }
  n->sibling_join = waitod(n->sibling->od, &n->sibling_code, NULL);
  return 0;
}

TEST(thread_creates_and_joins) {
  static struct nested n;
  struct thread sibling, joiner;
  REQUIRE_OK(thread_create(&sibling, sleepy_fn, (void *)20));
  n.sibling = &sibling;
  REQUIRE_OK(thread_create(&joiner, nested_fn, &n));
  CHECK_OK(thread_join(&joiner, NULL));
  CHECK_OK(n.child_create);
  CHECK_OK(n.child_join);
  CHECK_EQ(n.child_code, 61);
  CHECK_OK(n.sibling_join);
  CHECK_EQ(n.sibling_code, 4);
  CHECK_OK(thread_join(&sibling, NULL));
}

static int foreign_join_child(void *arg) {
  int reader = (int)(u64)arg;
  int od = -1;
  u64 count = 0;
  u8 buf[8];
  err_t e = sa_ipc_recv(reader, buf, sizeof(buf), NULL, &od, 1, &count, 5000);
  if (ERROR_SUCCESS != e || 1 != count || od < 0) {
    return 2;
  }
  u8 code = 0;
  if (ERROR_SUCCESS != (e = waitod(od, &code, NULL))) {
    test_note("foreign waitod on a thread handle: %s (%d)", error_name(e), e);
    return 1;
  }
  return (33 == code) ? 0 : 3;
}

TEST(thread_joins_from_another_process) {
  gate = 0;
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  struct thread t;
  REQUIRE_OK(thread_create(&t, gated_fn, (void *)33));
  int child = test_spawn(foreign_join_child, (void *)(u64)r);
  err_t e = sa_ipc_send(w, "t", 1, &t.od, 1, NULL, 5000);
  CHECK_OK(e);
  if (ERROR_SUCCESS != e) {
    UNUSED(sa_process_kill(child));
  }
  open_gate();
  CHECK_EQ(reap_within(child, 10000), (ERROR_SUCCESS == e) ? 0 : 137);
  CHECK_OK(thread_join(&t, NULL));
  close(r);
  close(w);
}

static u32 mxcsr_get(void) {
  u32 v;
  __asm__ volatile("stmxcsr %0" : "=m"(v));
  return v;
}

static void mxcsr_set(u32 v) {
  __asm__ volatile("ldmxcsr %0" : : "m"(v));
}

static int mxcsr_fn(void *arg) {
  *(u32 *)arg = mxcsr_get();
  mxcsr_set(0x1f80);
  return 0;
}

TEST(fpu_control_inherited) {
  u32 saved = mxcsr_get();
  // Round toward zero, every exception masked.
  u32 want = 0x7f80;
  mxcsr_set(want);
  static u32 seen;
  struct thread t;
  REQUIRE_OK(thread_create(&t, mxcsr_fn, &seen));
  CHECK_OK(thread_join(&t, NULL));
  CHECK_EQ(seen & 0xffc0, want & 0xffc0);
  CHECK_EQ(mxcsr_get(), want);
  mxcsr_set(saved);
}

static double fpu_work(u64 seed, u64 rounds) {
  double acc = (double)seed;
  for (u64 i = 1; i <= rounds; i++) {
    acc = acc * 1.0000001 + (double)(i % 7) * 0.5;
    if (0 == i % 2048) {
      thread_yield();
    }
  }
  return acc;
}

struct fpu_job {
  u64 seed;
  double result;
};

static u64 fpu_rounds;

static int fpu_fn(void *arg) {
  struct fpu_job *j = arg;
  j->result = fpu_work(j->seed, fpu_rounds);
  return 0;
}

TEST(fpu_registers_per_thread) {
  enum { N = 6 };
  fpu_rounds = test_scale(200000);
  static struct thread t[N];
  static struct fpu_job jobs[N];
  for (int i = 0; i < N; i++) {
    jobs[i].seed = (u64)i * 1000 + 3;
    REQUIRE_OK(thread_create(&t[i], fpu_fn, &jobs[i]));
  }
  double mine = fpu_work(99, fpu_rounds);
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  for (int i = 0; i < N; i++) {
    double alone = fpu_work(jobs[i].seed, fpu_rounds);
    CHECK_MSG(alone == jobs[i].result, "thread %d: %f, alone %f", i,
              jobs[i].result, alone);
  }
  CHECK(mine == fpu_work(99, fpu_rounds));
}

// Read every iteration, or the compiler folds the loop to a constant.
static volatile int fpu_one = 1;
static u64 fpu_spin_rounds;

// The loop makes no calls: XMM registers are caller-saved, so only a
// preemption mid-loop can find them live.
static int fpu_spin(void *arg) {
  double seed = *(double *)arg;
  double a = seed, b = seed + 1.0, c = seed + 2.0, d = seed + 3.0;
  for (u64 i = 0; i < fpu_spin_rounds; i++) {
    double step = (double)fpu_one;
    a += step;
    b += step;
    c += step;
    d += step;
  }
  double want = (double)fpu_spin_rounds;
  return a == seed + want && b == seed + 1.0 + want && c == seed + 2.0 + want &&
                 d == seed + 3.0 + want
             ? 0
             : 1;
}

// More processes than cores, each with its own seed so another's registers
// land far from its answer.
TEST_CASE(fpu_registers_survive_preemption_between_processes, 60000, 0) {
  enum { N = 8 };
  fpu_spin_rounds = test_scale(20000000);
  static double seeds[N];
  int children[N];
  for (int i = 0; i < N; i++) {
    seeds[i] = 1000.0 * (i + 1);
    children[i] = test_spawn(fpu_spin, &seeds[i]);
  }
  for (int i = 0; i < N; i++) {
    CHECK_MSG(0 == test_wait(children[i], 50000), "process %d lost FP state",
              i);
  }
}
