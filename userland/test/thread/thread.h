// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TEST_THREAD_H
#define TEST_THREAD_H
#include <error.h>
#include <stdbool.h>
#include <sys/thread.h>
#include <time.h>
#include <tls.h>
#include <typedefs.h>

#define THREAD_STACK_SIZE (64 * 1024)

typedef int (*thread_fn)(void *arg);

struct thread {
  int od;
  u64 tid;
  thread_fn fn;
  void *arg;
  void *stack;
  struct tls_tcb *tls;
};

// The thread runs fn(arg) on a fresh libc TLS block and exits with its
// return value. `t` must stay put until thread_join().
err_t thread_create(struct thread *t, thread_fn fn, void *arg);
// fsbase 0 means a fresh libc TLS block.
err_t thread_create_from(struct thread *t, thread_fn fn, void *arg,
                         int allocator, int handle_allocator, u64 fsbase);
// Joins, checks the tid, and frees what thread_create() made.
err_t thread_join(struct thread *t, u8 *code);
// For a thread that will never be joined in this process.
void thread_free(struct thread *t);

__attribute__((noreturn)) void thread_exit(u8 code);
void thread_yield(void);

err_t futex_wait(u32 *word, u32 expected, struct timespec *timeout);
// A futex_wait() timeout of `ms` milliseconds; `ms` is evaluated twice.
#define FUTEX_MS(ms)                                                           \
  (&(struct timespec){.tv_sec = (time_t)((ms) / 1000),                         \
                      .tv_nsec = (long)((ms) % 1000) * 1000000})
err_t futex_wake(u32 *word, u64 count, u64 *out_woken);
u64 futex_wake_n(u32 *word, u64 count);

struct futex_mutex {
  u32 word;
};
void futex_mutex_lock(struct futex_mutex *m);
void futex_mutex_unlock(struct futex_mutex *m);

u64 fs_read(u64 offset);
u64 uptime_ms(void);
// Polls with yields; false once timeout_ms passes first.
bool await_u32(const volatile u32 *p, u32 want, u64 timeout_ms);
bool await_at_least(const volatile u32 *p, u32 want, u64 timeout_ms);
// The od the next install would get, found by duplicating `any`.
int lowest_free_od(int any);
// test_wait() without its blocking reap: -1 for a child still alive after
// timeout_ms, which is killed and abandoned if a kill does not end it.
int reap_within(int process, u64 timeout_ms);
// An address in the user half with nothing mapped at it.
void *unmapped_page(void);

#endif
