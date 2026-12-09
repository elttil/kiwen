// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <atomic.h>
#include <lock.h>
#include <mmu.h>
#include <syscalls.h>
#include <task.h>
#include <timer.h>

// Keyed on the process and the virtual address: private to one process,
// and a key taken before a lazy page is backed stays right after.
struct futex_waiter {
  struct task *task;
  struct process *process;
  vaddr_t address;
  // Set by a waker, under the bucket lock, as it unlinks this waiter.
  u32 woken;
  struct futex_waiter *next;
};

#define FUTEX_BUCKETS 64

static struct {
  lock_t lock;
  struct futex_waiter *head;
} buckets[FUTEX_BUCKETS];

static u64 bucket_of(struct process *p, vaddr_t address) {
  u64 h = (u64)(uptr)p ^ (address >> 2);
  h ^= h >> 17;
  h *= 0x9E3779B97F4A7C15ULL;
  return (h >> 32) % FUTEX_BUCKETS;
}

bool futex_halted(const struct task *t, u64 now) {
  const struct futex_waiter *w = t->futex;
  return w && !atomic_load_u32(&w->woken) && now < t->futex_deadline;
}

static u64 futex_remaining(u64 deadline) {
  if (TIMEOUT_IPC_FOREVER == deadline) {
    return TIMEOUT_IPC_FOREVER;
  }
  u64 now = timer_get_ns();
  return (deadline > now) ? deadline - now : 0;
}

WARN_UNUSED err_t task_futex_wait(u64 address, struct ubuf word, u32 expected,
                                  u64 *timeout_ns) {
  if (0 != address % sizeof(u32)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct task *task = get_current_task();
  u64 deadline = (TIMEOUT_IPC_FOREVER == *timeout_ns)
                     ? TIMEOUT_IPC_FOREVER
                     : timer_get_ns() + *timeout_ns;
  struct futex_waiter w = {
      .task = task,
      .process = task->process,
      .address = address,
      .woken = 0,
      .next = NULL,
  };
  u64 b = bucket_of(w.process, w.address);

  lock_acquire(&buckets[b].lock);
  // Read under the bucket lock, which a waker takes after its store: either
  // this sees the new value, or the waker sees this waiter.
  u32 value;
  err_t read = copyin_atomic_u32(word, &value);
  if (ERROR_SUCCESS != read || value != expected) {
    lock_release(&buckets[b].lock);
    *timeout_ns = futex_remaining(deadline);
    return read;
  }
  w.next = buckets[b].head;
  buckets[b].head = &w;
  lock_release(&buckets[b].lock);

  task->futex_deadline = deadline;
  err_t result = ERROR_SUCCESS;
  for (;;) {
    if (atomic_load_u32(&w.woken)) {
      break;
    }
    if (task_kill_pending()) {
      result = ERROR_RESTART;
      break;
    }
    if (task_signal_claim()) {
      result = ERROR_RESTART;
      break;
    }
    if (timer_get_ns() >= task->futex_deadline) {
      result = ERROR_TIMEOUT;
      break;
    }
    // Published before the scan reads it: is_halted() checks `woken`.
    __atomic_store_n(&task->futex, &w, __ATOMIC_SEQ_CST);
    task_legacy_switch();
    __atomic_store_n(&task->futex, NULL, __ATOMIC_SEQ_CST);
  }

  // A waker holds the lock while it touches `w`, so `w` may leave this
  // stack only once the lock has been taken.
  lock_acquire(&buckets[b].lock);
  if (!w.woken) {
    struct futex_waiter **link = &buckets[b].head;
    for (; *link && *link != &w; link = &(*link)->next) {
    }
    sa_assert_check(*link);
    *link = w.next;
  } else {
    result = ERROR_SUCCESS;
  }
  lock_release(&buckets[b].lock);
  *timeout_ns = futex_remaining(deadline);
  return result;
}

WARN_UNUSED err_t task_futex_wake(u64 address, u64 count, u64 *out_woken) {
  if (0 != address % sizeof(u32)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!mmu_is_user_range((void *)address, 4)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct process *p = get_current_task()->process;
  u64 b = bucket_of(p, address);
  u64 woken = 0;
  int target = TASK_WAKE_NONE;

  lock_acquire(&buckets[b].lock);
  struct futex_waiter **link = &buckets[b].head;
  while (*link && woken < count) {
    struct futex_waiter *w = *link;
    if (w->process != p || w->address != address) {
      link = &w->next;
      continue;
    }
    *link = w->next;
    atomic_store_u32(&w->woken, 1);
    int t = task_wake_target(w->task);
    target = (0 == woken) ? t : TASK_WAKE_ALL;
    woken++;
  }
  lock_release(&buckets[b].lock);

  task_wake(target);
  *out_woken = woken;
  return ERROR_SUCCESS;
}
