// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef KPOLL_H
#define KPOLL_H
#include <list.h>
#include <lock.h>
#include <sys/kpoll.h>
#include <typedefs.h>

struct object;
struct task_anchor;
struct process;

// Lock order: obj->listeners_lock, then listener->lock, then
// kpoll->updates_lock.
struct listener {
  lock_t lock;
  int od;
  u64 identifier;
  void *object;

  // NULL before they are freed, under `lock`.
  struct kpoll *poll;
  struct object *obj;

  // Credited with this listener's wake hints. A reference held, since a
  // listener can outlive the task.
  struct task_anchor *owner;
  // The process whose od table `od` indexes. Compared, never dereferenced.
  struct process *registrant;

  u8 flags;

  bool has_sent_update;
  u8 object_type;
  bool oneshot;
};

DEFINE_LIST_STRUCT(list_listener, struct listener *)

struct kpoll {
  lock_t lock;
  lock_t updates_lock;
  // TODO: O(n) lookup by od.
  struct list_listener_ctx list;
  struct list_listener_ctx updates;
  // Index in `updates` the next kpoll_final() scan starts from.
  u64 updates_cursor;
  // Pays for every registration, the watched object's share included; held
  // until the kpoll is released.
  struct object *payer;
};

// `alloc` pays for this kpoll's watch lists and every listener added to them.
void kpoll_init(struct object *obj, struct object *alloc);

// Unregisters `listener` from the object it watches and frees it. The caller
// has removed it from kpoll->list and does not hold kpoll->lock.
void kpoll_teardown_listener(struct kpoll *kpoll, struct listener *listener);

// Tears down every listener `p` registered against `od`. Called before the
// od's own object_release(), while the watched object is still referenced.
void kpoll_close_listeners_for_od(struct process *p, int od,
                                  struct object *obj);
#endif // KPOLL_H
