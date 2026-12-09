// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef RWLOCK_H
#define RWLOCK_H
#include <lock.h>
#include <stdbool.h>
#include <typedefs.h>

// Spinning, writer-preferring, not recursive: a reader that takes it again
// while a writer waits deadlocks. Every spin services TLB shootdowns.
struct rwlock {
  volatile u32 readers;
  lock_t writer;
};

void rwlock_init(struct rwlock *l);
void rwlock_read_acquire(struct rwlock *l);
void rwlock_read_release(struct rwlock *l);
void rwlock_write_acquire(struct rwlock *l);
void rwlock_write_release(struct rwlock *l);
#endif // RWLOCK_H
