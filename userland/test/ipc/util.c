// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <string.h>
#include <sys/mman.h>
#include <sys/thread.h>
#include <sys/uptime.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <syscall.h>
#include <time.h>

#include "ipc_test.h"

static struct timespec timespec_from_ms(u64 ms) {
  if (TIMEOUT_IPC_FOREVER == ms) {
    return (struct timespec){.tv_sec = TIMEOUT_FOREVER_SEC};
  }
  if (TIMEOUT_IPC_DEFAULT == ms) {
    return (struct timespec){.tv_sec = TIMEOUT_DEFAULT_SEC};
  }
  return (struct timespec){.tv_sec = (time_t)(ms / 1000),
                           .tv_nsec = (long)(ms % 1000) * 1000000};
}

static u64 ms_from_timespec(struct timespec ts) {
  if (TIMEOUT_FOREVER_SEC <= ts.tv_sec) {
    return TIMEOUT_IPC_FOREVER;
  }
  if (TIMEOUT_DEFAULT_SEC == ts.tv_sec) {
    return TIMEOUT_IPC_DEFAULT;
  }
  return (u64)ts.tv_sec * 1000 + (u64)ts.tv_nsec / 1000000;
}

err_t raw_ipc_send_ts(int od, const void *buf, u64 length, const int *ods,
                      u64 od_count, struct timespec *timeout) {
  u64 sent = 0;
  return (err_t)syscall_long(SYS_IPC_SEND, (u64)od, (u64)buf, length,
                             (u64)ods, od_count, (u64)&sent, (u64)timeout, 0,
                             0, 0);
}

err_t raw_ipc_recv_ts(int od, void *buf, u64 length, u64 *out_len,
                      struct timespec *timeout) {
  u64 len = 0, count = 0;
  err_t e = (err_t)syscall_long(SYS_IPC_RECV, (u64)od, (u64)buf, length,
                                (u64)&len, 0, 0, (u64)&count, (u64)timeout, 0,
                                0);
  if (out_len) {
    *out_len = len;
  }
  return e;
}

err_t raw_ipc_send(int od, const void *buf, u64 length, const int *ods,
                   u64 od_count, u64 *timeout) {
  struct timespec ts = timespec_from_ms(*timeout);
  err_t e = raw_ipc_send_ts(od, buf, length, ods, od_count, &ts);
  *timeout = ms_from_timespec(ts);
  return e;
}

err_t raw_ipc_recv(int od, void *buf, u64 length, u64 *out_len, u64 *timeout) {
  struct timespec ts = timespec_from_ms(*timeout);
  err_t e = raw_ipc_recv_ts(od, buf, length, out_len, &ts);
  *timeout = ms_from_timespec(ts);
  return e;
}

u64 fill_queue(int writer, u64 size) {
  static char buf[IPC_MAX_MSG_SIZE];
  u64 n = 0;
  for (;;) {
    err_t e = sa_ipc_send(writer, buf, size, NULL, 0, NULL, 0);
    if (ERROR_WRITE_WOULD_BLOCK == e) {
      return n;
    }
    if (ERROR_SUCCESS != e) {
      test_check_fail(__FILE__, __LINE__, "fill_queue: send %llu: %s (%d)",
                      (unsigned long long)n, error_name(e), e);
      return n;
    }
    n++;
  }
}

u64 drain_queue(int reader) {
  static char buf[IPC_MAX_MSG_SIZE];
  u64 n = 0;
  while (ERROR_SUCCESS ==
         sa_ipc_recv(reader, buf, sizeof(buf), NULL, NULL, 0, NULL, 0)) {
    n++;
  }
  return n;
}

bool probe_recv(int reader, err_t want) {
  static char buf[IPC_MAX_MSG_SIZE];
  err_t e = sa_ipc_recv(reader, buf, sizeof(buf), NULL, NULL, 0, NULL, 0);
  if (e != want) {
    test_note("probe_recv(%d): got %s (%d), want %s (%d)", reader,
              error_name(e), e, error_name(want), want);
  }
  return e == want;
}

void fill_pattern(void *buf, u64 length, u64 seed) {
  u8 *p = buf;
  for (u64 i = 0; i < length; i++) {
    p[i] = (u8)(seed * 131 + i * 7 + (i >> 8));
  }
}

bool check_pattern(const void *buf, u64 length, u64 seed) {
  const u8 *p = buf;
  for (u64 i = 0; i < length; i++) {
    if (p[i] != (u8)(seed * 131 + i * 7 + (i >> 8))) {
      return false;
    }
  }
  return true;
}

int64_t live_objects(void) {
  int od = test_system_info_od();
  struct usage_system u;
  if (-1 == od || ERROR_SUCCESS != sa_system_usage(od, &u)) {
    return -1;
  }
  return (int64_t)u.live_objects;
}

int small_allocator(u64 frames) {
  int alloc;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_alloc_mint(sa_default_allocator(), ALLOC_TIER_BEST_EFFORT,
                         (u64)64 << 20, frames, &alloc))) {
    test_check_fail(__FILE__, __LINE__, "sa_alloc_mint: %s (%d)",
                    error_name(e), e);
    test_abort();
  }
  return alloc;
}

struct kevent kev(int od, u8 mod, u8 flags, u64 identifier) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = od;
  ev.mod = mod;
  ev.flags = flags;
  ev.identifier = identifier;
  return ev;
}

void kpoll_add(int kp, int od, u8 mod, u8 flags, u64 identifier) {
  struct kevent ev = kev(od, mod, flags, identifier);
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kp, &ev, 1, NULL, 0)) ||
      ((KEVENT_ADD_OD == mod || KEVENT_ADD_ONESHOT_OD == mod) &&
       KEVENT_KERNEL_RETURN != ev.mod)) {
    test_check_fail(__FILE__, __LINE__,
                    "kpoll mod %u on od %d: %s (%d), .mod %u", mod, od,
                    error_name(e), e, ev.mod);
    test_abort();
  }
}

size_t kpoll_wait(int kp, struct kevent *events, size_t n, i32 timeout) {
  memset(events, 0, n * sizeof(*events));
  size_t got = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = kpoll(kp, events, n, &got, timeout))) {
    test_check_fail(__FILE__, __LINE__, "kpoll wait: %s (%d)", error_name(e),
                    e);
    return 0;
  }
  return got;
}

static void __attribute__((noreturn)) thread_entry(struct test_thread *t) {
  int code = t->fn(t->arg);
  syscall(SYS_THREAD_EXIT, (u64)(u8)code, 0, 0, 0, 0);
  __builtin_unreachable();
}

#define THREAD_STACK_SIZE (64 * 1024)

void thread_start(struct test_thread *t, int (*fn)(void *), void *arg) {
  t->fn = fn;
  t->arg = arg;
  t->stack_size = THREAD_STACK_SIZE;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, t->stack_size,
                                    PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0,
                                    &t->stack))) {
    test_check_fail(__FILE__, __LINE__, "thread stack: %s (%d)",
                    error_name(e), e);
    test_abort();
  }
  memset(t->stack, 0, t->stack_size);
  if (ERROR_SUCCESS != (e = tls_create(&t->tls))) {
    test_check_fail(__FILE__, __LINE__, "tls_create: %s (%d)", error_name(e),
                    e);
    test_abort();
  }
  struct thread_start start = {
      .entry = (u64)thread_entry,
      .arg = (u64)t,
      // A return slot, as a call would leave it.
      .stack = (u64)t->stack + t->stack_size - 8,
      .fsbase = (u64)t->tls,
  };
  int alloc = sa_default_allocator();
  u64 tid = 0;
  if (ERROR_SUCCESS !=
      (e = (err_t)syscall(SYS_THREAD_CREATE, (u64)&start, (u64)alloc,
                          (u64)alloc, (u64)&t->od, (u64)&tid))) {
    test_check_fail(__FILE__, __LINE__, "SYS_THREAD_CREATE: %s (%d)",
                    error_name(e), e);
    test_abort();
  }
}

int thread_join(struct test_thread *t, u64 timeout_ms) {
  u64 deadline = now_ms() + timeout_ms;
  for (;;) {
    u8 code = 0;
    err_t e = waitod_nohang(t->od, &code, NULL);
    if (ERROR_SUCCESS == e) {
      close(t->od);
      tls_destroy(t->tls);
      UNUSED(sa_munmap(t->stack, t->stack_size));
      return code;
    }
    if (ERROR_WAITOD_WOULD_BLOCK != e) {
      test_check_fail(__FILE__, __LINE__, "thread waitod: %s (%d)",
                      error_name(e), e);
      return -1;
    }
    if (now_ms() > deadline) {
      return -1;
    }
    msleep(1);
  }
}

bool process_running(int process) {
  u8 code;
  return ERROR_WAITOD_WOULD_BLOCK == waitod_nohang(process, &code, NULL);
}

u64 now_ms(void) {
  return test_now_ns() / 1000000;
}

u8 *half_mapped_pages(void) {
  void *p;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0, &p))) {
    test_check_fail(__FILE__, __LINE__, "mmap: %s (%d)", error_name(e), e);
    test_abort();
  }
  if (ERROR_SUCCESS != (e = sa_munmap((u8 *)p + PAGE, PAGE))) {
    test_check_fail(__FILE__, __LINE__, "munmap: %s (%d)", error_name(e), e);
    test_abort();
  }
  return p;
}
