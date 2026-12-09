// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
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

static void spin_until(volatile u32 *p, u32 want, u64 deadline_ns) {
  while (want != __atomic_load_n(p, __ATOMIC_ACQUIRE) &&
         test_now_ns() < deadline_ns) {
  }
}

struct tlb {
  volatile u64 *volatile watched;
  u32 phase;
  u64 seen;
  u64 seen_at;
};

static struct tlb tlb;

// No syscalls while it waits: nothing but a shootdown flushes this core.
static int tlb_fn(void *arg) {
  u64 deadline = test_now_ns() + 20000000000ull;
  for (int i = 0; i < 1000; i++) {
    tlb.seen = *tlb.watched;
  }
  __atomic_store_n(&tlb.phase, 2, __ATOMIC_RELEASE);
  spin_until(&tlb.phase, 3, deadline);
  tlb.seen = *tlb.watched;
  __atomic_store_n(&tlb.phase, 4, __ATOMIC_RELEASE);
  spin_until(&tlb.phase, 5, deadline);
  u64 limit = test_now_ns() + 2000000000ull;
  while (0 == *tlb.watched && test_now_ns() < limit) {
  }
  tlb.seen_at = test_now_ns();
  tlb.seen = *tlb.watched;
  return 0;
}

TEST_CASE(tlb_sibling_sees_remap_and_fill, 30000, 0) {
  void *a;
  REQUIRE_OK(sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &a));
  *(volatile u64 *)a = 0x1111;
  tlb.watched = a;
  tlb.phase = 1;
  struct thread t;
  REQUIRE_OK(thread_create(&t, tlb_fn, NULL));
  CHECK(await_u32(&tlb.phase, 2, 10000));
  CHECK_EQ(tlb.seen, 0x1111);
  CHECK_OK(sa_munmap(a, 0x1000));
  void *b = NULL;
  CHECK_OK(sa_mmap(a, 0x1000, PROT_READ | PROT_WRITE,
                   MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &b));
  CHECK(a == b);
  *(volatile u64 *)b = 0x2222;
  __atomic_store_n(&tlb.phase, 3, __ATOMIC_RELEASE);
  CHECK(await_u32(&tlb.phase, 4, 10000));
  CHECK_MSG(0x2222 == tlb.seen, "sibling read %llx through a stale TLB entry",
            (unsigned long long)tlb.seen);

  void *c;
  REQUIRE_OK(sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &c));
  tlb.watched = c;
  __atomic_store_n(&tlb.phase, 5, __ATOMIC_RELEASE);
  msleep(20);
  *(volatile u64 *)c = 0x3333;
  u64 written_at = test_now_ns();
  CHECK_OK(thread_join(&t, NULL));
  CHECK_MSG(0x3333 == tlb.seen, "sibling never saw the first-touch fill");
  if (tlb.seen_at > written_at) {
    test_metric("fill_seen_after_us", (int64_t)((tlb.seen_at - written_at) / 1000));
  }
  UNUSED(sa_munmap(b, 0x1000));
  UNUSED(sa_munmap(c, 0x1000));
}

#define FILL_THREADS 4
#define FILL_PAGES 256
static u8 *fill_region;
static u32 fill_go;

static int fill_fn(void *arg) {
  u64 me = (u64)arg;
  while (!__atomic_load_n(&fill_go, __ATOMIC_ACQUIRE)) {
  }
  for (u64 p = 0; p < FILL_PAGES; p++) {
    fill_region[p * 0x1000 + me * 8] = (u8)(me + 1);
  }
  return 0;
}

TEST(concurrent_first_touches_all_land) {
  for (u64 round = 0; round < test_scale(4); round++) {
    REQUIRE_OK(sa_mmap(NULL, FILL_PAGES * 0x1000, PROT_READ | PROT_WRITE,
                       MAP_ANONYMOUS | MAP_PRIVATE, 0, 0,
                       (void **)&fill_region));
    struct thread t[FILL_THREADS];
    __atomic_store_n(&fill_go, 0, __ATOMIC_RELEASE);
    for (u64 i = 0; i < FILL_THREADS; i++) {
      REQUIRE_OK(thread_create(&t[i], fill_fn, (void *)i));
    }
    __atomic_store_n(&fill_go, 1, __ATOMIC_RELEASE);
    for (u64 i = 0; i < FILL_THREADS; i++) {
      CHECK_OK(thread_join(&t[i], NULL));
    }
    u32 lost = 0;
    for (u64 p = 0; p < FILL_PAGES; p++) {
      for (u64 i = 0; i < FILL_THREADS; i++) {
        lost += fill_region[p * 0x1000 + i * 8] != (u8)(i + 1);
      }
    }
    CHECK_EQ(lost, 0);
    UNUSED(sa_munmap(fill_region, FILL_PAGES * 0x1000));
  }
}

struct parked_io {
  int od;
  void *buffer;
  u32 parked;
  err_t result;
};

static struct parked_io pio;

static int recv_into_fn(void *arg) {
  u64 len = 0;
  __atomic_store_n(&pio.parked, 1, __ATOMIC_RELEASE);
  pio.result = sa_ipc_recv(pio.od, pio.buffer, 0x2000, &len, NULL, 0, NULL,
                           TIMEOUT_IPC_FOREVER);
  return 0;
}

TEST(recv_into_buffer_a_sibling_unmapped) {
  int w;
  REQUIRE_OK(sa_channel(&pio.od, &w));
  REQUIRE_OK(sa_mmap(NULL, 0x2000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &pio.buffer));
  struct thread t;
  REQUIRE_OK(thread_create(&t, recv_into_fn, NULL));
  CHECK(await_u32(&pio.parked, 1, 5000));
  msleep(50);
  CHECK_OK(sa_munmap(pio.buffer, 0x2000));
  static u8 message[0x1800];
  memset(message, 0xAB, sizeof(message));
  CHECK_OK(sa_ipc_send(w, message, sizeof(message), NULL, 0, NULL, 5000));
  CHECK_OK(thread_join(&t, NULL));
  CHECK_ERR(pio.result, ERROR_INVALID_USER_MEMORY);
  close(pio.od);
  close(w);
}

static int send_from_fn(void *arg) {
  __atomic_store_n(&pio.parked, 1, __ATOMIC_RELEASE);
  pio.result = sa_ipc_send(pio.od, pio.buffer, 0x1800, NULL, 0, NULL,
                           TIMEOUT_IPC_FOREVER);
  return 0;
}

static int fill_channel(int w) {
  static u8 filler[0x1000];
  int queued = 0;
  while (queued < 100000 && ERROR_SUCCESS == sa_ipc_send(w, filler, sizeof(filler),
                                                         NULL, 0, NULL, 0)) {
    queued++;
  }
  return queued;
}

static void drain_channel(int r, int queued) {
  static u8 filler[0x1000];
  for (int i = 0; i < queued; i++) {
    UNUSED(sa_ipc_recv(r, filler, sizeof(filler), NULL, NULL, 0, NULL, 5000));
  }
}

TEST(send_from_buffer_a_sibling_unmapped) {
  int r;
  REQUIRE_OK(sa_channel(&r, &pio.od));
  int queued = fill_channel(pio.od);
  REQUIRE_OK(sa_mmap(NULL, 0x2000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &pio.buffer));
  memset(pio.buffer, 0xCD, 0x2000);
  struct thread t;
  REQUIRE_OK(thread_create(&t, send_from_fn, NULL));
  CHECK(await_u32(&pio.parked, 1, 5000));
  msleep(50);
  CHECK_OK(sa_munmap(pio.buffer, 0x2000));
  drain_channel(r, queued);
  CHECK_OK(thread_join(&t, NULL));
  CHECK_ERR(pio.result, ERROR_INVALID_USER_MEMORY);
  close(r);
  close(pio.od);
}

enum sweep_case {
  SWEEP_RECV,
  SWEEP_SEND,
  SWEEP_KPOLL,
  SWEEP_WAITOD,
  SWEEP_MSLEEP,
  SWEEP_CASES,
};

static const char *const sweep_names[] = {"ipc_recv outputs", "ipc_send outputs",
                                          "kpoll events", "waitod outputs",
                                          "msleep in-out"};

struct sweep {
  enum sweep_case which;
  u8 *scratch;
  int r, w, kpoll;
  struct thread target;
  u32 parked;
  err_t result;
};

static struct sweep sw;

static int sweep_fn(void *arg) {
  u64 *s64 = (u64 *)sw.scratch;
  __atomic_store_n(&sw.parked, 1, __ATOMIC_RELEASE);
  switch (sw.which) {
  case SWEEP_RECV: {
    static u8 buffer[64];
    *(struct timespec *)&s64[3] =
        (struct timespec){.tv_sec = TIMEOUT_FOREVER_SEC};
    sw.result = syscall_long(SYS_IPC_RECV, (u64)sw.r, (u64)buffer,
                             sizeof(buffer), (u64)&s64[0], (u64)&s64[1], 1,
                             (u64)&s64[2], (u64)&s64[3],
                             (u64)sa_default_allocator(), 0);
    break;
  }
  case SWEEP_SEND: {
    static u8 buffer[0x1000];
    *(struct timespec *)&s64[1] =
        (struct timespec){.tv_sec = TIMEOUT_FOREVER_SEC};
    sw.result = syscall_long(SYS_IPC_SEND, (u64)sw.w, (u64)buffer,
                             sizeof(buffer), 0, 0, (u64)&s64[0], (u64)&s64[1],
                             0, 0, 0);
    break;
  }
  case SWEEP_KPOLL: {
    struct kevent *ev = (struct kevent *)sw.scratch;
    memset(ev, 0, sizeof(*ev));
    ev->mod = KEVENT_NOP_OD;
    sw.result = syscall(SYS_KPOLL, (u64)sw.kpoll, (u64)ev, 1, (u64)&s64[8], 0);
    break;
  }
  case SWEEP_WAITOD:
    sw.result = syscall(SYS_WAITOD, (u64)sw.target.od, (u64)&sw.scratch[0],
                        (u64)&s64[1], 0, 0);
    break;
  case SWEEP_MSLEEP: {
    // Re-issued with what is left, never read back here: an early return
    // can land just before the unmap.
    *(struct timespec *)&s64[0] = (struct timespec){.tv_sec = 3};
    u64 until = test_now_ns() + 3000000000ull;
    do {
      sw.result = syscall(SYS_SLEEP, (u64)&s64[0], 0, 0, 0, 0);
    } while (ERROR_SUCCESS == sw.result && test_now_ns() < until);
    break;
  }
  default:
    break;
  }
  return 0;
}

static int sleeper_fn(void *arg) {
  msleep(300);
  return 0;
}

static void sweep_one(enum sweep_case which) {
  memset(&sw, 0, sizeof(sw));
  sw.which = which;
  REQUIRE_OK(sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, (void **)&sw.scratch));
  memset(sw.scratch, 0, 0x1000);
  REQUIRE_OK(sa_channel(&sw.r, &sw.w));
  int queued = SWEEP_SEND == which ? fill_channel(sw.w) : 0;
  if (SWEEP_KPOLL == which) {
    REQUIRE_OK(sa_kpoll_create(&sw.kpoll));
    struct kevent add;
    memset(&add, 0, sizeof(add));
    add.od = sw.r;
    add.mod = KEVENT_ADD_OD;
    add.flags = KEVENT_CAN_READ;
    CHECK_OK(kpoll(sw.kpoll, &add, 1, NULL, 0));
  }
  if (SWEEP_WAITOD == which) {
    REQUIRE_OK(thread_create(&sw.target, sleeper_fn, NULL));
  }
  struct thread t;
  REQUIRE_OK(thread_create(&t, sweep_fn, NULL));
  CHECK(await_u32(&sw.parked, 1, 5000));
  msleep(50);
  CHECK_OK(sa_munmap(sw.scratch, 0x1000));
  u64 v = 7;
  if (SWEEP_RECV == which || SWEEP_KPOLL == which) {
    CHECK_OK(sa_ipc_send(sw.w, &v, sizeof(v), NULL, 0, NULL, 5000));
  }
  drain_channel(sw.r, queued);
  CHECK_OK(thread_join(&t, NULL));
  if (SWEEP_WAITOD == which) {
    CHECK_OK(thread_join(&sw.target, NULL));
  }
  if (SWEEP_KPOLL == which) {
    close(sw.kpoll);
  }
  close(sw.r);
  close(sw.w);
  CHECK_MSG(ERROR_INVALID_USER_MEMORY == sw.result,
            "%s unmapped mid-wait: %s (%d)", sweep_names[which],
            error_name(sw.result), sw.result);
}

TEST(outputs_unmapped_mid_wait_fail_cleanly) {
  for (int c = 0; c < SWEEP_CASES; c++) {
    sweep_one((enum sweep_case)c);
  }
}

struct blocked_recv {
  int r;
  u32 parked;
  err_t result;
  u64 value;
};

static int blocked_recv_fn(void *arg) {
  struct blocked_recv *b = arg;
  __atomic_store_n(&b->parked, 1, __ATOMIC_RELEASE);
  b->result = sa_ipc_recv(b->r, &b->value, sizeof(b->value), NULL, NULL, 0,
                          NULL, 10000);
  return 0;
}

TEST(close_under_a_blocked_recv) {
  static struct blocked_recv b;
  int w;
  REQUIRE_OK(sa_channel(&b.r, &w));
  struct thread t;
  REQUIRE_OK(thread_create(&t, blocked_recv_fn, &b));
  CHECK(await_u32(&b.parked, 1, 5000));
  msleep(50);
  close(b.r);
  u64 v = 0x5151;
  CHECK_OK(sa_ipc_send(w, &v, sizeof(v), NULL, 0, NULL, 5000));
  CHECK_OK(thread_join(&t, NULL));
  CHECK_OK(b.result);
  CHECK_EQ(b.value, 0x5151);
  close(w);
}

static u64 churn_rounds;
static u32 churn_bad;

static int mmap_churn_fn(void *arg) {
  u64 me = (u64)arg;
  for (u64 round = 0; round < churn_rounds; round++) {
    u64 pages = 1 + (round + me) % 8;
    u64 *p;
    if (ERROR_SUCCESS != sa_mmap(NULL, pages * 0x1000, PROT_READ | PROT_WRITE,
                                 MAP_ANONYMOUS | MAP_PRIVATE, 0, 0,
                                 (void **)&p)) {
      __atomic_fetch_add(&churn_bad, 1, __ATOMIC_RELAXED);
      continue;
    }
    u64 tag = (me << 48) | (round << 8);
    for (u64 i = 0; i < pages * 512; i += 61) {
      if (0 != p[i]) {
        __atomic_fetch_add(&churn_bad, 1, __ATOMIC_RELAXED);
      }
      p[i] = tag | i;
    }
    thread_yield();
    for (u64 i = 0; i < pages * 512; i += 61) {
      if ((tag | i) != p[i]) {
        __atomic_fetch_add(&churn_bad, 1, __ATOMIC_RELAXED);
      }
    }
    if (ERROR_SUCCESS != sa_munmap(p, pages * 0x1000)) {
      __atomic_fetch_add(&churn_bad, 1, __ATOMIC_RELAXED);
    }
  }
  return 0;
}

TEST_CASE(mmap_munmap_from_many_threads, 30000, 0) {
  enum { N = 4 };
  churn_rounds = test_scale(300);
  struct thread t[N];
  for (u64 i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], mmap_churn_fn, (void *)(i + 1)));
  }
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(churn_bad, 0);
}

static int od_churn_fn(void *arg) {
  u64 me = (u64)arg;
  for (u64 round = 0; round < churn_rounds; round++) {
    int r, w, copy;
    if (ERROR_SUCCESS != sa_channel(&r, &w)) {
      __atomic_fetch_add(&churn_bad, 1, __ATOMIC_RELAXED);
      continue;
    }
    if (ERROR_SUCCESS != sa_dup(w, 0, &copy)) {
      __atomic_fetch_add(&churn_bad, 1, __ATOMIC_RELAXED);
      copy = -1;
    }
    u64 v = (me << 32) | round;
    u64 got = 0;
    if (ERROR_SUCCESS !=
            sa_ipc_send(copy >= 0 ? copy : w, &v, sizeof(v), NULL, 0, NULL,
                        1000) ||
        ERROR_SUCCESS != sa_ipc_recv(r, &got, sizeof(got), NULL, NULL, 0, NULL,
                                     1000) ||
        got != v) {
      __atomic_fetch_add(&churn_bad, 1, __ATOMIC_RELAXED);
    }
    close(r);
    close(w);
    if (copy >= 0) {
      close(copy);
    }
  }
  return 0;
}

TEST_CASE(od_table_churn_from_many_threads, 30000, 0) {
  enum { N = 4 };
  churn_rounds = test_scale(500);
  struct thread t[N];
  for (u64 i = 0; i < N; i++) {
    REQUIRE_OK(thread_create(&t[i], od_churn_fn, (void *)(i + 1)));
  }
  for (int i = 0; i < N; i++) {
    CHECK_OK(thread_join(&t[i], NULL));
  }
  CHECK_EQ(churn_bad, 0);
}

TEST(undo_od_outputs) {
  int keep_r, keep_w;
  REQUIRE_OK(sa_channel(&keep_r, &keep_w));
  u64 bad = (u64)unmapped_page();
  int alloc = sa_default_allocator();
  int before = lowest_free_od(keep_r);
  CHECK_ERR(syscall(SYS_DUP, (u64)keep_r, 0, bad, (u64)alloc, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_EQ(lowest_free_od(keep_r), before);
  int r = -1;
  CHECK_ERR(syscall(SYS_CHANNEL, (u64)&r, bad, (u64)alloc, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_EQ(lowest_free_od(keep_r), before);

  int rr, ww, a, b;
  REQUIRE_OK(sa_channel(&rr, &ww));
  REQUIRE_OK(sa_channel(&a, &b));
  CHECK_OK(sa_ipc_send(ww, "x", 1, &a, 1, NULL, 5000));
  close(a);
  before = lowest_free_od(keep_r);
  u8 buf[8];
  u64 len, count;
  CHECK_ERR(syscall_long(SYS_IPC_RECV, (u64)rr, (u64)buf, sizeof(buf),
                         (u64)&len, bad, 1, (u64)&count, 0, (u64)alloc, 0),
            ERROR_INVALID_USER_MEMORY);
  CHECK_EQ(lowest_free_od(keep_r), before);
  close(rr);
  close(ww);
  close(b);
  close(keep_r);
  close(keep_w);
}

TEST(undo_mmap_output) {
  u64 bad = (u64)unmapped_page();
  int alloc = sa_default_allocator();
  void *fixed = (void *)0x7000000000ULL;
  CHECK_ERR(syscall_long(SYS_MMAP, (u64)fixed, 0x1000, PROT_READ | PROT_WRITE,
                         MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, bad,
                         (u64)alloc, 0, 0),
            ERROR_INVALID_USER_MEMORY);
  void *again = NULL;
  CHECK_OK(sa_mmap(fixed, 0x1000, PROT_READ | PROT_WRITE,
                   MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &again));
  CHECK(again == fixed);
  UNUSED(sa_munmap(fixed, 0x1000));
}

TEST(undo_fork_outputs) {
  int keep_r, keep_w;
  REQUIRE_OK(sa_channel(&keep_r, &keep_w));
  u64 bad = (u64)unmapped_page();
  int alloc = sa_default_allocator();
  int before = lowest_free_od(keep_r);
  int child = -1;
  err_t e = syscall(SYS_FORK, bad, (u64)&child, (u64)alloc, (u64)alloc, 0);
  if (ERROR_SUCCESS == e) {
    test_check_fail(__FILE__, __LINE__, "fork with an unmapped pid ran");
    _exit(99);
  }
  CHECK_ERR(e, ERROR_INVALID_USER_MEMORY);
  CHECK_EQ(lowest_free_od(keep_r), before);
  pid_t pid = -1;
  e = syscall(SYS_FORK, (u64)&pid, bad, (u64)alloc, (u64)alloc, 0);
  if (ERROR_SUCCESS == e) {
    test_check_fail(__FILE__, __LINE__, "fork with an unmapped handle ran");
    _exit(99);
  }
  CHECK_ERR(e, ERROR_INVALID_USER_MEMORY);
  CHECK_EQ(lowest_free_od(keep_r), before);
  close(keep_r);
  close(keep_w);
}
