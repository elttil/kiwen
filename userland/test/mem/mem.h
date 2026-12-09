// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TEST_MEM_H
#define TEST_MEM_H
#include <stdbool.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/usage.h>
#include <syscall.h>
#include <syscalls.h>
#include <typedefs.h>

#include "harness.h"

#define PAGE ((size_t)4096)
#define MIB ((size_t)1 << 20)

#define MEM_ANON (MAP_PRIVATE | MAP_ANONYMOUS)
#define MEM_SHARED_ANON (MAP_SHARED | MAP_ANONYMOUS)
#define MEM_RW (PROT_READ | PROT_WRITE)

// Exit codes of a mem_probe() child.
#define MEM_NO_FAULT 0
#define MEM_FAULTED 139
#define MEM_FAULTED_ELSEWHERE 140
#define MEM_WRONG_SIGNAL 141

// Aborts the test on failure.
void *mem_map(size_t length);
void *mem_map_flags(size_t length, int flags);
// A range that was free a moment ago, for MAP_FIXED.
void *mem_free_range(size_t length);
err_t mem_map_fixed(void *addr, size_t length, int flags, void **out);

// Touches every page of [addr, addr + length) in a child. MEM_FAULTED if
// the first fault was a SIGSEGV inside that range.
int mem_probe(void *addr, size_t length, bool write);

// Writes every page with a SIGSEGV handler that exits the process with
// MEM_FAULTED, so it returns only if nothing faulted.
int mem_touch_here(void *addr, size_t length);

void mem_fill(void *p, size_t length, u64 seed);
// Offset of the first byte differing from mem_fill(seed), or -1.
long mem_verify(const void *p, size_t length, u64 seed);
bool mem_all_zero(const void *p, size_t length);

bool mem_self_usage(struct usage_process *out);
bool mem_system_usage(struct usage_system *out);
int mem_lowest_free_od(void);

int mem_mint(u64 tier, u64 virtual_limit, u64 resident_frames);

__attribute__((noreturn)) void mem_raw_exit(u64 code);

// A thread parked on a futex until mem_thread_stop(), which makes the
// process multithreaded.
struct mem_thread {
  int od;
  u64 tid;
  void *stack;
  u32 stop;
};
bool mem_thread_start(struct mem_thread *t);
bool mem_thread_start_fn(struct mem_thread *t, void (*fn)(void *), void *arg);
void mem_thread_stop(struct mem_thread *t);
void mem_thread_join(struct mem_thread *t);

#endif // TEST_MEM_H
