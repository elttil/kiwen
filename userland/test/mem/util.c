// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/thread.h>
#include <sys/wait.h>
#include <tls.h>
#include <unistd.h>

#include "mem.h"

void mem_raw_exit(u64 code) {
  syscall(SYS_EXIT, code, 0, 0, 0, 0);
  for (;;) {
  }
}

void *mem_map_flags(size_t length, int flags) {
  void *p = NULL;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, length, MEM_RW, flags, -1, 0, &p))) {
    test_check_fail(__FILE__, __LINE__, "mmap(%zu, 0x%x): %s (%d)", length,
                    flags, error_name(e), e);
    test_abort();
  }
  return p;
}

void *mem_map(size_t length) {
  return mem_map_flags(length, MEM_ANON);
}

void *mem_free_range(size_t length) {
  void *p = mem_map(length);
  err_t e;
  if (ERROR_SUCCESS != (e = sa_munmap(p, length))) {
    test_check_fail(__FILE__, __LINE__, "probe munmap: %s (%d)",
                    error_name(e), e);
    test_abort();
  }
  return p;
}

err_t mem_map_fixed(void *addr, size_t length, int flags, void **out) {
  void *ignored;
  return sa_mmap(addr, length, MEM_RW, MAP_FIXED | flags, -1, 0,
                 out ? out : &ignored);
}

struct probe {
  volatile char *addr;
  size_t length;
  bool write;
};

static volatile u64 probe_lo;
static volatile u64 probe_hi;

static void probe_dispatch(unsigned long signo, void *frame,
                           unsigned long extra) {
  (void)frame;
  u64 code = MEM_WRONG_SIGNAL;
  if (SIGSEGV == signo) {
    code = (extra >= probe_lo && extra < probe_hi) ? MEM_FAULTED
                                                   : MEM_FAULTED_ELSEWHERE;
  }
  mem_raw_exit(code);
}

static void probe_arm(void *addr, size_t length) {
  probe_lo = (u64)addr & ~(u64)(PAGE - 1);
  probe_hi = (u64)addr + length;
  if (ERROR_SUCCESS != sa_signal_dispatch(probe_dispatch) ||
      ERROR_SUCCESS != sa_sigaction(SIGSEGV, 1)) {
    mem_raw_exit(TEST_CHILD_FAILED);
  }
}

int mem_touch_here(void *addr, size_t length) {
  probe_arm(addr, length);
  volatile char *c = addr;
  for (size_t off = 0; off < length; off += PAGE) {
    c[off] = (char)0x5c;
  }
  return MEM_NO_FAULT;
}

static int probe_child(void *arg) {
  struct probe *p = arg;
  probe_arm((void *)p->addr, p->length);
  for (size_t off = 0; off < p->length; off += PAGE) {
    if (p->write) {
      p->addr[off] = (char)0x5c;
    } else {
      (void)p->addr[off];
    }
  }
  if (p->length > 0) {
    if (p->write) {
      p->addr[p->length - 1] = (char)0x5c;
    } else {
      (void)p->addr[p->length - 1];
    }
  }
  mem_raw_exit(MEM_NO_FAULT);
}

int mem_probe(void *addr, size_t length, bool write) {
  struct probe p = {addr, length, write};
  return test_wait(test_spawn(probe_child, &p), 20000);
}

static u64 pattern(u64 seed, size_t i) {
  u64 x = seed ^ (i / 8) * 0x9e3779b97f4a7c15ull;
  x ^= x >> 29;
  x *= 0xbf58476d1ce4e5b9ull;
  return x ^ (x >> 32);
}

void mem_fill(void *p, size_t length, u64 seed) {
  u8 *b = p;
  for (size_t i = 0; i < length; i++) {
    b[i] = (u8)(pattern(seed, i) >> (8 * (i % 8)));
  }
}

long mem_verify(const void *p, size_t length, u64 seed) {
  const u8 *b = p;
  for (size_t i = 0; i < length; i++) {
    if (b[i] != (u8)(pattern(seed, i) >> (8 * (i % 8)))) {
      return (long)i;
    }
  }
  return -1;
}

bool mem_all_zero(const void *p, size_t length) {
  const volatile u8 *b = p;
  for (size_t i = 0; i < length; i++) {
    if (b[i]) {
      return false;
    }
  }
  return true;
}

bool mem_self_usage(struct usage_process *out) {
  int self;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_process_self(&self))) {
    test_note("process_self: %s (%d)", error_name(e), e);
    return false;
  }
  u64 pid = 0;
  UNUSED(sa_process_pid(OD_SELF, &pid));
  static struct usage_process records[64];
  u64 total = 0;
  e = sa_process_snapshot(self, records, 64, &total);
  close(self);
  if (ERROR_SUCCESS != e) {
    test_note("process_snapshot: %s (%d)", error_name(e), e);
    return false;
  }
  for (u64 i = 0; i < total && i < 64; i++) {
    if (records[i].pid == pid) {
      *out = records[i];
      return true;
    }
  }
  return false;
}

bool mem_system_usage(struct usage_system *out) {
  int od = test_system_info_od();
  return od >= 0 && ERROR_SUCCESS == sa_system_usage(od, out);
}

int mem_lowest_free_od(void) {
  int od = -1;
  if (ERROR_SUCCESS != sa_dup(1, 0, &od)) {
    return -1;
  }
  close(od);
  return od;
}

int mem_mint(u64 tier, u64 virtual_limit, u64 resident_frames) {
  int od = -1;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_alloc_mint(sa_default_allocator(), tier,
                                          virtual_limit, resident_frames,
                                          &od))) {
    test_check_fail(__FILE__, __LINE__, "alloc_mint(%llu, %llu): %s (%d)",
                    (unsigned long long)virtual_limit,
                    (unsigned long long)resident_frames, error_name(e), e);
    test_abort();
  }
  return od;
}

#define THREAD_STACK (64 * 1024)

static void parked(void *arg) {
  struct mem_thread *t = arg;
  while (0 == __atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) {
    syscall(SYS_FUTEX_WAIT, (u64)&t->stop, 0, 0, 0, 0);
  }
  syscall(SYS_THREAD_EXIT, 0, 0, 0, 0, 0);
}

bool mem_thread_start_fn(struct mem_thread *t, void (*fn)(void *),
                         void *arg) {
  t->stop = 0;
  t->od = -1;
  if (ERROR_SUCCESS != sa_mmap(NULL, THREAD_STACK, MEM_RW, MEM_ANON, -1, 0,
                               &t->stack)) {
    return false;
  }
  u64 *top = (u64 *)((u8 *)t->stack + THREAD_STACK);
  top[-1] = 0;
  struct thread_start start = {
      .entry = (u64)fn,
      .arg = (u64)arg,
      .stack = (u64)&top[-1],
      .fsbase = (u64)tls_self(),
  };
  int alloc = sa_default_allocator();
  err_t e = syscall(SYS_THREAD_CREATE, (u64)&start, (u64)alloc, (u64)alloc,
                    (u64)&t->od, (u64)&t->tid);
  if (ERROR_SUCCESS != e) {
    test_note("thread_create: %s (%d)", error_name(e), e);
    UNUSED(sa_munmap(t->stack, THREAD_STACK));
    return false;
  }
  return true;
}

bool mem_thread_start(struct mem_thread *t) {
  return mem_thread_start_fn(t, parked, t);
}

void mem_thread_join(struct mem_thread *t) {
  err_t e;
  do {
    e = waitod(t->od, NULL, NULL);
  } while (ERROR_RESTART == e);
  close(t->od);
  UNUSED(sa_munmap(t->stack, THREAD_STACK));
}

void mem_thread_stop(struct mem_thread *t) {
  __atomic_store_n(&t->stop, 1, __ATOMIC_RELEASE);
  u64 woken;
  syscall(SYS_FUTEX_WAKE, (u64)&t->stop, 1, (u64)&woken, 0, 0);
  mem_thread_join(t);
}
