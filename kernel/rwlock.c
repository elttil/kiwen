// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/tlb.h>
#include <atomic.h>
#include <rwlock.h>

extern volatile u32 tlb_shootdown_waiters;

static void spin(void) {
  if (0 != atomic_load_u32(&tlb_shootdown_waiters)) {
    tlb_quiesce();
  }
  __asm__ volatile("pause");
}

static bool writer_held(struct rwlock *l) {
  return 0 != __atomic_load_n((volatile u32 *)&l->writer, __ATOMIC_SEQ_CST);
}

void rwlock_init(struct rwlock *l) {
  l->readers = 0;
  lock_release(&l->writer);
}

// The increment and the writer check, against the writer's lock and its
// reader check, are each sequentially consistent: one side always sees
// the other.
void rwlock_read_acquire(struct rwlock *l) {
  for (;;) {
    while (writer_held(l)) {
      spin();
    }
    __atomic_fetch_add(&l->readers, 1, __ATOMIC_SEQ_CST);
    if (!writer_held(l)) {
      return;
    }
    __atomic_fetch_sub(&l->readers, 1, __ATOMIC_SEQ_CST);
  }
}

void rwlock_read_release(struct rwlock *l) {
  __atomic_fetch_sub(&l->readers, 1, __ATOMIC_RELEASE);
}

void rwlock_write_acquire(struct rwlock *l) {
  lock_acquire(&l->writer);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  while (0 != __atomic_load_n(&l->readers, __ATOMIC_SEQ_CST)) {
    spin();
  }
}

void rwlock_write_release(struct rwlock *l) {
  lock_release(&l->writer);
}
