// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <typedefs.h>

typedef volatile u32 lock_t;

int lock_try(lock_t *lock);
void lock_acquire(lock_t *lock);
void lock_release(lock_t *lock);

#define lock_init(lock) lock_release(lock)
