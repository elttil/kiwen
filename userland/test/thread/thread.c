// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "thread.h"

#include <sys/mman.h>
#include <sys/wait.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

#include "harness.h"

__attribute__((noreturn)) void thread_exit(u8 code) {
  syscall(SYS_THREAD_EXIT, code, 0, 0, 0, 0);
  __builtin_unreachable();
}

__attribute__((noreturn)) static void thread_entry(struct thread *t) {
  thread_exit((u8)t->fn(t->arg));
}

err_t thread_create_from(struct thread *t, thread_fn fn, void *arg,
                         int allocator, int handle_allocator, u64 fsbase) {
  t->od = -1;
  t->tid = 0;
  t->fn = fn;
  t->arg = arg;
  t->tls = NULL;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, THREAD_STACK_SIZE, PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &t->stack))) {
    return e;
  }
  if (0 == fsbase) {
    if (ERROR_SUCCESS != (e = tls_create(&t->tls))) {
      UNUSED(sa_munmap(t->stack, THREAD_STACK_SIZE));
      return e;
    }
    fsbase = (u64)t->tls;
  }
  u64 *top = (u64 *)((u8 *)t->stack + THREAD_STACK_SIZE);
  // As if called: rsp is 8 mod 16, over a null return slot.
  top[-1] = 0;
  struct thread_start start = {
      .entry = (u64)thread_entry,
      .arg = (u64)t,
      .stack = (u64)&top[-1],
      .fsbase = fsbase,
  };
  e = syscall(SYS_THREAD_CREATE, (u64)&start, (u64)(i64)allocator,
              (u64)(i64)handle_allocator, (u64)&t->od, (u64)&t->tid);
  if (ERROR_SUCCESS != e) {
    thread_free(t);
  }
  return e;
}

err_t thread_create(struct thread *t, thread_fn fn, void *arg) {
  int alloc = sa_default_allocator();
  return thread_create_from(t, fn, arg, alloc, alloc, 0);
}

void thread_free(struct thread *t) {
  if (t->tls) {
    tls_destroy(t->tls);
    t->tls = NULL;
  }
  if (t->stack) {
    UNUSED(sa_munmap(t->stack, THREAD_STACK_SIZE));
    t->stack = NULL;
  }
}

err_t thread_join(struct thread *t, u8 *code) {
  pid_t tid = 0;
  u8 c = 0;
  err_t e;
  do {
    e = waitod(t->od, &c, &tid);
  } while (ERROR_RESTART == e);
  if (ERROR_SUCCESS == e) {
    CHECK_EQ((u64)tid, t->tid);
    if (code) {
      *code = c;
    }
  }
  close(t->od);
  t->od = -1;
  thread_free(t);
  return e;
}

void thread_yield(void) {
  struct timespec ts = {0};
  syscall(SYS_SLEEP, (u64)&ts, 0, 0, 0, 0);
}

u64 futex_wake_n(u32 *word, u64 count) {
  u64 woken = 0;
  UNUSED(futex_wake(word, count, &woken));
  return woken;
}

// 0 free, 1 locked, 2 locked with waiters.
void futex_mutex_lock(struct futex_mutex *m) {
  u32 c = 0;
  if (__atomic_compare_exchange_n(&m->word, &c, 1, false, __ATOMIC_ACQUIRE,
                                  __ATOMIC_RELAXED)) {
    return;
  }
  if (2 != c) {
    c = __atomic_exchange_n(&m->word, 2, __ATOMIC_ACQUIRE);
  }
  while (0 != c) {
    UNUSED(futex_wait(&m->word, 2, NULL));
    c = __atomic_exchange_n(&m->word, 2, __ATOMIC_ACQUIRE);
  }
}

void futex_mutex_unlock(struct futex_mutex *m) {
  if (1 != __atomic_fetch_sub(&m->word, 1, __ATOMIC_RELEASE)) {
    __atomic_store_n(&m->word, 0, __ATOMIC_RELEASE);
    futex_wake_n(&m->word, 1);
  }
}

u64 fs_read(u64 offset) {
  u64 v;
  __asm__ volatile("movq %%fs:(%1), %0" : "=r"(v) : "r"(offset));
  return v;
}

u64 uptime_ms(void) {
  struct timespec ts = {0};
  syscall(SYS_UPTIME, (u64)&ts, 0, 0, 0, 0);
  return (u64)ts.tv_sec * 1000 + (u64)ts.tv_nsec / 1000000;
}

bool await_u32(const volatile u32 *p, u32 want, u64 timeout_ms) {
  u64 deadline = test_now_ns() + timeout_ms * 1000000ull;
  while (__atomic_load_n(p, __ATOMIC_ACQUIRE) != want) {
    if (test_now_ns() > deadline) {
      return false;
    }
    thread_yield();
  }
  return true;
}

bool await_at_least(const volatile u32 *p, u32 want, u64 timeout_ms) {
  u64 deadline = test_now_ns() + timeout_ms * 1000000ull;
  while (__atomic_load_n(p, __ATOMIC_ACQUIRE) < want) {
    if (test_now_ns() > deadline) {
      return false;
    }
    thread_yield();
  }
  return true;
}

int lowest_free_od(int any) {
  int od = -1;
  if (ERROR_SUCCESS != sa_dup(any, 0, &od)) {
    return -1;
  }
  close(od);
  return od;
}

void *unmapped_page(void) {
  void *page = NULL;
  if (ERROR_SUCCESS != sa_mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                               MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &page)) {
    return (void *)0x7f0000000000ULL;
  }
  UNUSED(sa_munmap(page, 0x1000));
  return page;
}

static bool poll_reap(int process, u64 timeout_ms, u8 *code, err_t *e) {
  u64 deadline = test_now_ns() + timeout_ms * 1000000ull;
  while (ERROR_WAITOD_WOULD_BLOCK ==
         (*e = waitod_nohang(process, code, NULL))) {
    if (test_now_ns() > deadline) {
      return false;
    }
    msleep(1);
  }
  return true;
}

int reap_within(int process, u64 timeout_ms) {
  u8 code = 0;
  err_t e;
  if (!poll_reap(process, timeout_ms, &code, &e)) {
    UNUSED(sa_process_kill(process));
    u64 killed = test_now_ns();
    if (!poll_reap(process, 2000, &code, &e)) {
      bool late = poll_reap(process, 30000, &code, &e);
      test_note("child still alive 2s after a kill; %s %llums after it",
                late ? "reaped" : "abandoned",
                (unsigned long long)((test_now_ns() - killed) / 1000000));
    }
    close(process);
    return -1;
  }
  close(process);
  return ERROR_SUCCESS == e ? code : 254;
}
