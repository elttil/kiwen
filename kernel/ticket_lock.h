// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TICKET_LOCK_H
#define TICKET_LOCK_H
#include <typedefs.h>

// A FIFO-fair spinlock, for locks where test-and-set `lock_t` starves a core.
typedef struct {
  volatile u32 next_ticket;
  volatile u32 now_serving;
} ticket_lock_t;

void ticket_lock_init(ticket_lock_t *lock);
void ticket_lock_acquire(ticket_lock_t *lock);
void ticket_lock_release(ticket_lock_t *lock);
#endif // TICKET_LOCK_H
