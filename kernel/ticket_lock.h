// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TICKET_LOCK_H
#define TICKET_LOCK_H
#include <typedefs.h>

// A FIFO-fair spinlock, for locks where the plain test-and-set `lock_t`
// starves a core under genuine multi-core contention - see task_list_lock
// (kernel/task.c), which every task switch on every core takes. A bare
// `lock bts` retry loop has no ordering guarantee between contenders; a
// ticket lock does by construction: each acquirer takes a numbered ticket
// (atomic fetch-and-add, so strict arrival order) and waits for
// `now_serving` to reach it.
//
// Deliberately a separate type from `lock_t` rather than a
// replacement: this is twice `lock_t`'s size, and `lock_t` is used at ~75
// call sites that have never shown the symptom.
typedef struct {
  volatile u32 next_ticket;
  volatile u32 now_serving;
} ticket_lock_t;

void ticket_lock_init(ticket_lock_t *lock);
void ticket_lock_acquire(ticket_lock_t *lock);
void ticket_lock_release(ticket_lock_t *lock);
#endif // TICKET_LOCK_H
