// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef IPC_TEST_H
#define IPC_TEST_H
#include <stdbool.h>
#include <stdint.h>
#include <sys/kpoll.h>
#include <syscalls.h>
#include <time.h>
#include <tls.h>
#include <unistd.h>

#include "harness.h"

// kernel/channel.h and kernel/task.h; not exported to userland.
#define IPC_MAX_MSG_SIZE (32 * 1024)
#define IPC_QUEUE_CAPACITY (40 * 1024)
#define TASK_OD_LIMIT (1 << 20)
#define PAGE 4096

// The syscalls themselves, for the in-out timeout libc hides. `timeout` is
// in ms, with TIMEOUT_IPC_FOREVER/TIMEOUT_IPC_DEFAULT, converted both ways.
err_t raw_ipc_send(int od, const void *buf, u64 length, const int *ods,
                   u64 od_count, u64 *timeout);
err_t raw_ipc_recv(int od, void *buf, u64 length, u64 *out_len, u64 *timeout);
// The timeout pointer exactly as the kernel takes it; NULL is forever.
err_t raw_ipc_send_ts(int od, const void *buf, u64 length, const int *ods,
                      u64 od_count, struct timespec *timeout);
err_t raw_ipc_recv_ts(int od, void *buf, u64 length, u64 *out_len,
                      struct timespec *timeout);

// How many `size`-byte messages went in before ERROR_WRITE_WOULD_BLOCK.
u64 fill_queue(int writer, u64 size);
// Messages received at timeout 0 until the queue is empty.
u64 drain_queue(int reader);
// Whether a timeout-0 recv on `reader` returns `want`.
bool probe_recv(int reader, err_t want);

void fill_pattern(void *buf, u64 length, u64 seed);
bool check_pattern(const void *buf, u64 length, u64 seed);

// -1 without the system-info od.
int64_t live_objects(void);

// An allocator with room for `frames` resident frames, from the default one.
int small_allocator(u64 frames);

struct kevent kev(int od, u8 mod, u8 flags, u64 identifier);
// Registers one event at timeout 0, and requires it to land.
void kpoll_add(int kp, int od, u8 mod, u8 flags, u64 identifier);
// Harvests at most `n` events, waiting up to `timeout` ms.
size_t kpoll_wait(int kp, struct kevent *events, size_t n, i32 timeout);

// A thread of this process running fn(arg); its result is the thread's
// exit code. fn may only make syscalls: libc is not thread-safe.
struct test_thread {
  int od;
  void *stack;
  u64 stack_size;
  struct tls_tcb *tls;
  int (*fn)(void *);
  void *arg;
};
void thread_start(struct test_thread *t, int (*fn)(void *), void *arg);
// The thread's code, or -1 if it is still running after timeout_ms.
int thread_join(struct test_thread *t, u64 timeout_ms);

// Reaps the child, and answers false, once it has exited.
bool process_running(int process);

u64 now_ms(void);

// Two pages, the second unmapped again; the first stays mapped.
u8 *half_mapped_pages(void);
#endif // IPC_TEST_H
