// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"
#include "thread.h"

#define KERNEL_HALF 0xffffffff80000000ULL
#define NON_CANONICAL 0x0000800000000000ULL

static u32 park_word;

static int park_futex_fn(void *arg) {
  UNUSED(futex_wait(&park_word, 0, NULL));
  return 1;
}

static int park_recv_fn(void *arg) {
  u64 v;
  UNUSED(sa_ipc_recv((int)(u64)arg, &v, sizeof(v), NULL, NULL, 0, NULL,
                     TIMEOUT_IPC_FOREVER));
  return 1;
}

static int park_sleep_fn(void *arg) {
  msleep(600000);
  return 1;
}

static int park_join_fn(void *arg) {
  struct thread *t = arg;
  UNUSED(waitod(t->od, NULL, NULL));
  return 1;
}

static int park_kpoll_fn(void *arg) {
  int reader = (int)(u64)arg;
  int kp = -1;
  if (ERROR_SUCCESS != sa_kpoll_create(&kp)) {
    return 2;
  }
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = reader;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  UNUSED(kpoll(kp, &ev, 1, NULL, 0));
  memset(&ev, 0, sizeof(ev));
  size_t n = 0;
  UNUSED(kpoll(kp, &ev, 1, &n, -1));
  return 1;
}

static volatile u32 never_set;

static int spin_forever_fn(void *arg) {
  while (!never_set) {
  }
  return 0;
}

static int exit_from_thread_fn(void *arg) {
  msleep(30);
  exit(42);
}

enum park_kind {
  PARK_FUTEX,
  PARK_RECV,
  PARK_SLEEP,
  PARK_JOIN,
  PARK_KPOLL,
  PARK_SPIN,
  PARK_KINDS,
};

static const char *const park_names[] = {"futex_wait", "ipc_recv", "msleep",
                                         "waitod on a thread", "kpoll",
                                         "a spin"};

#define PARK_ALL ((1u << PARK_KINDS) - 1)

struct siblings_arg {
  int ready_writer;
  bool exit_from_thread;
  u32 kinds;
};

static void tell_ready(int writer) {
  u64 v = 1;
  UNUSED(sa_ipc_send(writer, &v, sizeof(v), NULL, 0, NULL, 5000));
}

static bool await_ready(int reader, u64 timeout_ms) {
  u64 v;
  return ERROR_SUCCESS == sa_ipc_recv(reader, &v, sizeof(v), NULL, NULL, 0,
                                      NULL, timeout_ms);
}

static int siblings_child(void *arg) {
  struct siblings_arg *a = arg;
  static struct thread t[PARK_KINDS + 2];
  int r, w;
  if (ERROR_SUCCESS != sa_channel(&r, &w)) {
    return 3;
  }
  static const thread_fn fns[] = {park_futex_fn, park_recv_fn, park_sleep_fn,
                                  park_join_fn,  park_kpoll_fn, spin_forever_fn};
  void *args[] = {NULL, (void *)(u64)r, NULL, &t[PARK_KINDS], (void *)(u64)r,
                  NULL};
  if ((a->kinds & (1u << PARK_JOIN)) &&
      ERROR_SUCCESS != thread_create(&t[PARK_KINDS], park_futex_fn, NULL)) {
    return 4;
  }
  for (int k = 0; k < PARK_KINDS; k++) {
    if ((a->kinds & (1u << k)) &&
        ERROR_SUCCESS != thread_create(&t[k], fns[k], args[k])) {
      return 4;
    }
  }
  msleep(30);
  if (a->exit_from_thread) {
    if (ERROR_SUCCESS !=
        thread_create(&t[PARK_KINDS + 1], exit_from_thread_fn, NULL)) {
      return 5;
    }
  } else {
    tell_ready(a->ready_writer);
  }
  UNUSED(futex_wait(&park_word, 0, NULL));
  return 6;
}

static void park_kind_name(u32 kinds, char *buf, size_t size) {
  if (PARK_ALL == kinds) {
    snprintf(buf, size, "every kind of wait");
    return;
  }
  snprintf(buf, size, "%s", park_names[__builtin_ctz(kinds)]);
}

static int exit_case(u32 kinds) {
  struct siblings_arg a = {
      .ready_writer = -1, .exit_from_thread = true, .kinds = kinds};
  return reap_within(test_spawn(siblings_child, &a), 10000);
}

static int kill_case(u32 kinds, int ready_r, int ready_w) {
  struct siblings_arg a = {
      .ready_writer = ready_w, .exit_from_thread = false, .kinds = kinds};
  int child = test_spawn(siblings_child, &a);
  CHECK(await_ready(ready_r, 10000));
  msleep(30);
  u64 start = test_now_ns();
  CHECK_OK(sa_process_kill(child));
  int code = reap_within(child, 10000);
  if (PARK_ALL == kinds) {
    test_metric("kill_to_reap_us", (int64_t)((test_now_ns() - start) / 1000));
  }
  return code;
}

TEST_CASE(exit_from_thread_ends_all, 90000, 0) {
  for (int k = 0; k <= PARK_KINDS; k++) {
    u32 kinds = PARK_KINDS == k ? PARK_ALL : 1u << k;
    int code = exit_case(kinds);
    char what[32];
    park_kind_name(kinds, what, sizeof(what));
    CHECK_MSG(42 == code, "exit() with a sibling in %s: code %d", what, code);
  }
}

TEST_CASE(kill_ends_parked_threads, 90000, 0) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  for (int k = 0; k <= PARK_KINDS; k++) {
    u32 kinds = PARK_KINDS == k ? PARK_ALL : 1u << k;
    u64 start = test_now_ns();
    int code = kill_case(kinds, r, w);
    char what[32];
    park_kind_name(kinds, what, sizeof(what));
    CHECK_MSG(137 == code, "kill with a sibling in %s: code %d after %llums",
              what, code, (unsigned long long)((test_now_ns() - start) / 1000000));
  }
  close(r);
  close(w);
}

struct waits_arg {
  int ready_writer;
  int hold_reader;
  int hold_writer;
};

static int waits_on_child(void *arg) {
  struct waits_arg *a = arg;
  close(a->hold_writer);
  int grandchild = -1;
  pid_t pid = fork_handle(&grandchild);
  if (0 == pid) {
    u64 v;
    UNUSED(sa_ipc_recv(a->hold_reader, &v, sizeof(v), NULL, NULL, 0, NULL,
                       20000));
    _exit(0);
  }
  if (-1 == pid) {
    return 3;
  }
  tell_ready(a->ready_writer);
  UNUSED(waitod(grandchild, NULL, NULL));
  return 4;
}

TEST_CASE(kill_ends_a_waitod_on_a_live_child, 30000, 0) {
  int r, w, hold_r, hold_w;
  REQUIRE_OK(sa_channel(&r, &w));
  REQUIRE_OK(sa_channel(&hold_r, &hold_w));
  struct waits_arg a = {
      .ready_writer = w, .hold_reader = hold_r, .hold_writer = hold_w};
  int child = test_spawn(waits_on_child, &a);
  CHECK(await_ready(r, 10000));
  msleep(30);
  CHECK_OK(sa_process_kill(child));
  CHECK_EQ(reap_within(child, 10000), 137);
  close(hold_w);
  close(hold_r);
  close(r);
  close(w);
}

static int kill_via_handle_child(void *arg) {
  struct thread t;
  if (ERROR_SUCCESS != thread_create(&t, park_futex_fn, NULL)) {
    return 3;
  }
  err_t e = sa_signal_send(t.od, SIGKILL);
  msleep(5000);
  return ERROR_SUCCESS == e ? 4 : 5;
}

TEST(sigkill_via_thread_handle_kills_process) {
  CHECK_EQ(reap_within(test_spawn(kill_via_handle_child, NULL), 10000), 137);
}

static int fault_fn(void *arg) {
  *(volatile u64 *)arg = 1;
  return 0;
}

static int fault_child(void *arg) {
  struct thread t;
  if (ERROR_SUCCESS != thread_create(&t, fault_fn, unmapped_page())) {
    return 3;
  }
  UNUSED(futex_wait(&park_word, 0, NULL));
  return 4;
}

TEST(fault_in_thread_kills_process) {
  CHECK_EQ(reap_within(test_spawn(fault_child, NULL), 10000), 128 + SIGSEGV);
}

static __attribute__((noinline)) void stack_user(void *arg) {
  volatile u8 buf[64];
  buf[0] = 1;
  buf[63] = buf[0];
  thread_exit(0);
}

static err_t raw_create(u64 entry, u64 stack, u64 fsbase, int *od, u64 *tid) {
  struct thread_start start = {
      .entry = entry, .arg = 0, .stack = stack, .fsbase = fsbase};
  int alloc = sa_default_allocator();
  return syscall(SYS_THREAD_CREATE, (u64)&start, (u64)alloc, (u64)alloc,
                 (u64)od, (u64)tid);
}

static int bad_start_child(void *arg) {
  bool bad_stack = 0 != arg;
  u64 page = (u64)unmapped_page();
  int od = -1;
  u64 tid = 0;
  err_t e = bad_stack ? raw_create((u64)stack_user, page + 0xff8,
                                   (u64)tls_self(), &od, &tid)
                      : raw_create(page, page + 0xff8, (u64)tls_self(), &od,
                                   &tid);
  if (ERROR_SUCCESS != e) {
    return 3;
  }
  UNUSED(waitod(od, NULL, NULL));
  return 4;
}

TEST(unmapped_entry_or_stack_faults) {
  CHECK_EQ(reap_within(test_spawn(bad_start_child, (void *)0), 10000),
           128 + SIGSEGV);
  CHECK_EQ(reap_within(test_spawn(bad_start_child, (void *)1), 10000),
           128 + SIGSEGV);
}

static u32 raw_ran;

static void raw_entry(void *arg) {
  __atomic_store_n(&raw_ran, 1, __ATOMIC_RELEASE);
  thread_exit(0);
}

TEST(create_refuses_bad_start_fields) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  void *stack;
  REQUIRE_OK(sa_mmap(NULL, THREAD_STACK_SIZE, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &stack));
  u64 top = (u64)stack + THREAD_STACK_SIZE - 8;
  u64 fs = (u64)tls_self();
  u64 entry = (u64)raw_entry;
  const u64 bad[] = {KERNEL_HALF, NON_CANONICAL, 0xffff800000000000ULL,
                     (u64)-8};
  int before = lowest_free_od(r);
  raw_ran = 0;
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    int od = -1;
    u64 tid = 0;
    CHECK_ERR(raw_create(bad[i], top, fs, &od, &tid), ERROR_INVALID_ARGUMENT);
    CHECK_ERR(raw_create(entry, bad[i], fs, &od, &tid), ERROR_INVALID_ARGUMENT);
    CHECK_ERR(raw_create(entry, top, bad[i], &od, &tid),
              ERROR_INVALID_ARGUMENT);
    CHECK_EQ(od, -1);
    CHECK_EQ(lowest_free_od(r), before);
  }
  msleep(50);
  CHECK_EQ(raw_ran, 0);
  UNUSED(sa_munmap(stack, THREAD_STACK_SIZE));
  close(r);
  close(w);
}

TEST(create_refuses_bad_pointers) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  void *stack;
  REQUIRE_OK(sa_mmap(NULL, THREAD_STACK_SIZE, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &stack));
  u64 hole = (u64)unmapped_page();
  struct thread_start start = {.entry = (u64)raw_entry,
                               .stack = (u64)stack + THREAD_STACK_SIZE - 8,
                               .fsbase = (u64)tls_self()};
  int alloc = sa_default_allocator();
  int od = -1;
  u64 tid = 0;
  int before = lowest_free_od(r);
  raw_ran = 0;
  const u64 bad[] = {0, hole, KERNEL_HALF, NON_CANONICAL};
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    CHECK_ERR(syscall(SYS_THREAD_CREATE, bad[i], (u64)alloc, (u64)alloc,
                      (u64)&od, (u64)&tid),
              ERROR_INVALID_USER_MEMORY);
    CHECK_ERR(syscall(SYS_THREAD_CREATE, (u64)&start, (u64)alloc, (u64)alloc,
                      bad[i], (u64)&tid),
              ERROR_INVALID_USER_MEMORY);
    CHECK_EQ(lowest_free_od(r), before);
    CHECK_ERR(syscall(SYS_THREAD_CREATE, (u64)&start, (u64)alloc, (u64)alloc,
                      (u64)&od, bad[i]),
              ERROR_INVALID_USER_MEMORY);
    CHECK_EQ(lowest_free_od(r), before);
  }
  msleep(100);
  CHECK_MSG(0 == raw_ran, "a thread whose od or tid was lost ran");
  UNUSED(sa_munmap(stack, THREAD_STACK_SIZE));
  close(r);
  close(w);
}

TEST(create_refuses_bad_allocators) {
  int r, w;
  REQUIRE_OK(sa_channel(&r, &w));
  void *stack;
  REQUIRE_OK(sa_mmap(NULL, THREAD_STACK_SIZE, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &stack));
  struct thread_start start = {.entry = (u64)raw_entry,
                               .stack = (u64)stack + THREAD_STACK_SIZE - 8,
                               .fsbase = (u64)tls_self()};
  int alloc = sa_default_allocator();
  int before = lowest_free_od(r);
  const u64 bad[] = {(u64)-1, (u64)(i64)r, (u64)(i64)before, 1u << 20,
                     0x100000000ULL};
  raw_ran = 0;
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    int od = -1;
    u64 tid = 0;
    CHECK_ERR(syscall(SYS_THREAD_CREATE, (u64)&start, bad[i], (u64)alloc,
                      (u64)&od, (u64)&tid),
              ERROR_INVALID_OD);
    CHECK_ERR(syscall(SYS_THREAD_CREATE, (u64)&start, (u64)alloc, bad[i],
                      (u64)&od, (u64)&tid),
              ERROR_INVALID_OD);
    CHECK_EQ(od, -1);
  }
  CHECK_EQ(lowest_free_od(r), before);
  msleep(50);
  CHECK_EQ(raw_ran, 0);
  UNUSED(sa_munmap(stack, THREAD_STACK_SIZE));
  close(r);
  close(w);
}

static int last_thread_fn(void *arg) {
  msleep(50);
  return 9;
}

static int last_thread_child(void *arg) {
  static struct thread t;
  if (ERROR_SUCCESS != thread_create(&t, last_thread_fn, NULL)) {
    return 3;
  }
  thread_exit(5);
}

TEST(last_thread_exit_ends_process_with_zero) {
  CHECK_EQ(reap_within(test_spawn(last_thread_child, NULL), 10000), 0);
}

struct first_exits {
  int to_parent;
  int from_parent;
};

static int outliving_fn(void *arg) {
  struct first_exits *f = arg;
  u64 v;
  if (ERROR_SUCCESS != sa_ipc_recv(f->from_parent, &v, sizeof(v), NULL, NULL,
                                   0, NULL, 10000)) {
    return 3;
  }
  v = 2;
  UNUSED(sa_ipc_send(f->to_parent, &v, sizeof(v), NULL, 0, NULL, 5000));
  return 9;
}

static int first_exits_child(void *arg) {
  static struct thread t;
  if (ERROR_SUCCESS != thread_create(&t, outliving_fn, arg)) {
    return 3;
  }
  tell_ready(((struct first_exits *)arg)->to_parent);
  thread_exit(5);
}

TEST(first_thread_exits_while_others_run) {
  int up_r, up_w, down_r, down_w;
  REQUIRE_OK(sa_channel(&up_r, &up_w));
  REQUIRE_OK(sa_channel(&down_r, &down_w));
  struct first_exits f = {.to_parent = up_w, .from_parent = down_r};
  int child = test_spawn(first_exits_child, &f);
  CHECK(await_ready(up_r, 10000));
  msleep(50);
  CHECK_ERR(waitod_nohang(child, NULL, NULL), ERROR_WAITOD_WOULD_BLOCK);
  u64 v = 1;
  CHECK_OK(sa_ipc_send(down_w, &v, sizeof(v), NULL, 0, NULL, 5000));
  v = 0;
  CHECK_OK(sa_ipc_recv(up_r, &v, sizeof(v), NULL, NULL, 0, NULL, 10000));
  CHECK_EQ(v, 2);
  CHECK_EQ(reap_within(child, 10000), 0);
  close(up_r);
  close(up_w);
  close(down_r);
  close(down_w);
}

static int exec_refused_child(void *arg) {
  struct thread t;
  if (ERROR_SUCCESS != thread_create(&t, park_futex_fn, NULL)) {
    return 3;
  }
  err_t e = sa_munmap_all_except(NULL, 0);
  __atomic_store_n(&park_word, 1, __ATOMIC_RELEASE);
  futex_wake_n(&park_word, 1);
  UNUSED(thread_join(&t, NULL));
  return ERROR_OPERATION_NOT_SUPPORTED == e ? 0 : 4;
}

TEST(exec_teardown_refused_while_siblings_run) {
  CHECK_EQ(reap_within(test_spawn(exec_refused_child, NULL), 10000), 0);
}

static u32 fork_stop;

static int fork_spin_fn(void *arg) {
  u64 *counter = arg;
  while (!__atomic_load_n(&fork_stop, __ATOMIC_ACQUIRE)) {
    __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
  }
  return 0;
}

static struct thread fork_threads[2];
static u64 fork_counters[2];
static u64 fork_marker;

static int fork_child(void *arg) {
  u64 c0 = __atomic_load_n(&fork_counters[0], __ATOMIC_RELAXED);
  u64 c1 = __atomic_load_n(&fork_counters[1], __ATOMIC_RELAXED);
  msleep(30);
  int bad = 0;
  bad |= (c0 != fork_counters[0] || c1 != fork_counters[1]) ? 1 : 0;
  bad |= (0x7777 != fork_marker) ? 2 : 0;
  bad |= (ERROR_WAITOD_WOULD_BLOCK !=
          waitod_nohang(fork_threads[0].od, NULL, NULL))
             ? 4
             : 0;
  bad |= (ERROR_WAITOD_WOULD_BLOCK !=
          waitod_nohang(fork_threads[1].od, NULL, NULL))
             ? 8
             : 0;
  return bad;
}

TEST(fork_copies_only_the_caller) {
  fork_stop = 0;
  fork_marker = 0x7777;
  REQUIRE_OK(thread_create(&fork_threads[0], fork_spin_fn, &fork_counters[0]));
  REQUIRE_OK(thread_create(&fork_threads[1], fork_spin_fn, &fork_counters[1]));
  msleep(20);
  CHECK_EQ(reap_within(test_spawn(fork_child, NULL), 10000), 0);
  u64 c0 = __atomic_load_n(&fork_counters[0], __ATOMIC_RELAXED);
  msleep(20);
  CHECK_GT(__atomic_load_n(&fork_counters[0], __ATOMIC_RELAXED), c0);
  __atomic_store_n(&fork_stop, 1, __ATOMIC_RELEASE);
  CHECK_OK(thread_join(&fork_threads[0], NULL));
  CHECK_OK(thread_join(&fork_threads[1], NULL));
}

static __thread u64 forker_tls = 11;

struct fork_from_thread {
  pid_t parent_pid;
  err_t wait;
  u8 code;
};

static int forker_fn(void *arg) {
  struct fork_from_thread *f = arg;
  forker_tls = 0x5eed;
  u64 local = 0xfeed;
  int child = -1;
  pid_t pid = fork_handle(&child);
  if (-1 == pid) {
    return 1;
  }
  if (0 == pid) {
    int bad = 0;
    bad |= (0x5eed != forker_tls) ? 1 : 0;
    bad |= (0xfeed != local) ? 2 : 0;
    bad |= (getpid() == f->parent_pid) ? 4 : 0;
    bad |= (tls_self() != tls_self()->self) ? 8 : 0;
    _exit(bad);
  }
  f->wait = waitod(child, &f->code, NULL);
  close(child);
  return 0;
}

TEST(fork_from_a_secondary_thread) {
  static struct fork_from_thread f;
  f.parent_pid = getpid();
  f.code = 0xFF;
  struct thread t;
  REQUIRE_OK(thread_create(&t, forker_fn, &f));
  u8 code = 0xFF;
  CHECK_OK(thread_join(&t, &code));
  CHECK_EQ(code, 0);
  CHECK_OK(f.wait);
  CHECK_EQ(f.code, 0);
  CHECK_EQ(forker_tls, 11);
}

static u32 tight_gate;

static int tight_fn(void *arg) {
  while (0 == __atomic_load_n(&tight_gate, __ATOMIC_ACQUIRE)) {
    UNUSED(futex_wait(&tight_gate, 0, NULL));
  }
  return 0;
}

static u32 tight_fill(struct thread *t, u32 max, int bounded, int keep_od,
                      err_t *last) {
  u32 n = 0;
  int alloc = sa_default_allocator();
  for (; n < max; n++) {
    int before = lowest_free_od(keep_od);
    if (ERROR_SUCCESS != (*last = thread_create_from(&t[n], tight_fn, NULL,
                                                     bounded, alloc, 0))) {
      CHECK_EQ(lowest_free_od(keep_od), before);
      break;
    }
  }
  return n;
}

static void tight_release(struct thread *t, u32 n) {
  __atomic_store_n(&tight_gate, 1, __ATOMIC_RELEASE);
  futex_wake_n(&tight_gate, (u64)-1);
  for (u32 i = 0; i < n; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  __atomic_store_n(&tight_gate, 0, __ATOMIC_RELEASE);
}

// Explicit: a create that fails for memory panics the kernel.
TEST(tight_allocator_fails_and_recovers) {
  enum { MAX = 64 };
  static struct thread t[MAX];
  int bounded = -1;
  REQUIRE_OK(sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                           8 << 20, 64, &bounded));
  err_t last = ERROR_SUCCESS;
  u32 n = tight_fill(t, MAX, bounded, bounded, &last);
  CHECK_GE(n, 1);
  CHECK_LT(n, MAX);
  CHECK_ERR(last, ERROR_NO_MEMORY);
  tight_release(t, n);
  u32 again = 0;
  for (int attempt = 0; attempt < 40 && again < n; attempt++) {
    msleep(25);
    again = tight_fill(t, MAX, bounded, bounded, &last);
    if (again < n) {
      tight_release(t, again);
    }
  }
  CHECK_MSG(again >= n, "%u threads fit at first, %u after joining them", n,
            again);
  test_note("%u threads in 64 frames", n);
  if (again >= n) {
    tight_release(t, again);
  }
  close(bounded);
}

static int nop_fn(void *arg) {
  return 3;
}

TEST(create_join_churn) {
  u64 rounds = test_scale(300);
  for (u64 i = 0; i < rounds; i++) {
    struct thread t;
    u8 code = 0;
    REQUIRE_OK(thread_create(&t, nop_fn, NULL));
    REQUIRE_OK(thread_join(&t, &code));
    REQUIRE_EQ(code, 3);
  }
}

TEST_CASE(bounded_churn_does_not_leak, 60000, 0) {
  int bounded = -1;
  REQUIRE_OK(sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                           8 << 20, 512, &bounded));
  int alloc = sa_default_allocator();
  u64 rounds = test_scale(1000);
  u64 done = 0;
  err_t e = ERROR_SUCCESS;
  for (; done < rounds; done++) {
    struct thread t;
    if (ERROR_SUCCESS != (e = thread_create_from(&t, nop_fn, NULL, bounded,
                                                 alloc, 0))) {
      break;
    }
    UNUSED(thread_join(&t, NULL));
  }
  CHECK_MSG(done == rounds, "stopped after %llu threads from 512 frames: %s (%d)",
            (unsigned long long)done, error_name(e), e);
  close(bounded);
}

TEST(handle_allocator_exhaustion) {
  enum { MAX = 1024 };
  static struct thread t[MAX];
  int small = -1;
  REQUIRE_OK(sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                           1 << 20, 8, &small));
  int alloc = sa_default_allocator();
  u32 n = 0;
  err_t e = ERROR_SUCCESS;
  for (; n < MAX; n++) {
    int before = lowest_free_od(small);
    if (ERROR_SUCCESS !=
        (e = thread_create_from(&t[n], tight_fn, NULL, alloc, small, 0))) {
      CHECK_EQ(lowest_free_od(small), before);
      break;
    }
  }
  CHECK_LT(n, MAX);
  if (n < MAX) {
    CHECK_ERR(e, ERROR_NO_MEMORY);
  }
  CHECK_GE(n, 1);
  test_note("%u handles in 8 frames", n);
  tight_release(t, n);
  e = ERROR_NO_MEMORY;
  for (int attempt = 0; attempt < 40 && ERROR_SUCCESS != e; attempt++) {
    msleep(25);
    e = thread_create_from(&t[0], tight_fn, NULL, alloc, small, 0);
  }
  CHECK_OK(e);
  if (ERROR_SUCCESS == e) {
    tight_release(t, 1);
  }
  close(small);
}
