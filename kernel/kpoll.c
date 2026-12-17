// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <error.h>
#include <kpoll.h>
#include <task.h>
#include <timer.h>

DEFINE_LIST_FUNCTIONS(list_listener, struct listener *)

// Only if the slot still holds `listener`: another core may have replaced it
// while the caller had updates_lock dropped.
static void kpoll_updates_remove_if(struct kpoll *kpoll, u32 index,
                                    struct listener *listener) {
  lock_acquire(&kpoll->updates_lock);
  struct listener *check;
  if (list_listener_get(&kpoll->updates, index, &check) && check == listener) {
    list_listener_remove(&kpoll->updates, index);
  }
  lock_release(&kpoll->updates_lock);
}

static void listener_free(struct listener *listener) {
  task_anchor_release(listener->owner);
  kfree(listener);
}

void kpoll_unlink_listener(struct kpoll *kpoll, u32 index,
                           struct listener *listener) {
  list_listener_remove(&kpoll->list, index);
  lock_acquire(&listener->lock);
  listener->poll = NULL;
  if (listener->has_sent_update) {
    listener->has_sent_update = false;
    kpoll_updates_remove_if(kpoll, listener->update_index, listener);
  }
  bool on_obj = NULL != listener->obj;
  lock_release(&listener->lock);
  if (on_obj) {
    return;
  }
  listener_free(listener);
}

// Under kpoll->lock, for a listener on kpoll->list.
static void kpoll_unlink_found(struct kpoll *kpoll, struct listener *listener) {
  kpoll_unlink_listener(kpoll, listener->list_index, listener);
}

void listener_unlink_obj(struct listener *listener) {
  lock_acquire(&listener->lock);
  listener->obj = NULL;
  struct kpoll *poll = listener->poll;
  if (!poll) {
    lock_release(&listener->lock);
    listener_free(listener);
    return;
  }
  // Queued, so the next kpoll() finds it and frees it. Cannot fail: a
  // listener on kpoll->list has a slot reserved in `updates`.
  if (!listener->has_sent_update) {
    lock_acquire(&poll->updates_lock);
    bool queued = list_listener_add(&poll->updates, NULL, listener,
                                    &listener->update_index);
    sa_assert_check(queued);
    lock_release(&poll->updates_lock);
    listener->has_sent_update = true;
  }
  lock_release(&listener->lock);
}

void kpoll_close_listeners_for_od(struct process *p, int od,
                                  struct object *obj) {
  // Matches the registering process too: another process can watch obj
  // under the same od number. `od` and `registrant` never change after
  // registration, so they are read without listener->lock.
  lock_acquire(&obj->listeners_lock);
  if (obj->inline_listener) {
    struct listener *listener = obj->inline_listener;
    if (listener->od == od && listener->registrant == p) {
      obj->inline_listener = NULL;
      listener_unlink_obj(listener);
    }
  }
  for (u32 i = 0; obj->listeners; i++) {
    struct listener *listener;
    if (!list_listener_get(obj->listeners, i, &listener)) {
      break;
    }
    if (!listener) {
      continue;
    }
    if (listener->od != od) {
      continue;
    }
    if (listener->registrant != p) {
      continue;
    }
    list_listener_remove(obj->listeners, i);
    listener_unlink_obj(listener);
  }
  lock_release(&obj->listeners_lock);
}

#define KPOLL_CLEAR_BATCH 16
#define KPOLL_COPY_BATCH 16

static WARN_UNUSED err_t kpoll_flush_out(struct ubuf events, size_t base,
                                         const struct kevent *out_batch,
                                         size_t count) {
  struct ubuf slot;
  TRY(ubuf_slice(events, base * sizeof(*out_batch), count * sizeof(*out_batch),
                 &slot));
  return copyout(slot, out_batch, count * sizeof(*out_batch));
}

static WARN_UNUSED err_t kpoll_final(struct kpoll *kpoll, struct ubuf events,
                                     size_t nevents, size_t *nchanges) {
  size_t ch = 0;
  struct kevent out_batch[KPOLL_COPY_BATCH];
  size_t out_count = 0;
  struct listener *batch_listener[KPOLL_COPY_BATCH];
  u32 batch_slot[KPOLL_COPY_BATCH];
  lock_acquire(&kpoll->updates_lock);
  u32 span = kpoll->updates.length;
  u32 entries = (u32)list_listener_num_entries(&kpoll->updates);
  lock_release(&kpoll->updates_lock);
  if (0 == entries) {
    *nchanges = 0;
    return ERROR_SUCCESS;
  }
  u32 start = span ? (u32)(kpoll->updates_cursor % span) : 0;
  u32 n = 0;
  for (; n < span && ch < nevents;) {
    size_t nbatch = 0;
    lock_acquire(&kpoll->updates_lock);
    if (0 == list_listener_num_entries(&kpoll->updates)) {
      lock_release(&kpoll->updates_lock);
      break;
    }
    for (; n < span && nbatch < KPOLL_COPY_BATCH && ch + nbatch < nevents;
         n++) {
      u32 j = (start + n) % span;
      struct listener *listener = NULL;
      if (!list_listener_get(&kpoll->updates, j, &listener)) {
        continue;
      }
      if (!listener) {
        continue;
      }
      batch_listener[nbatch] = listener;
      batch_slot[nbatch] = j;
      nbatch++;
    }
    lock_release(&kpoll->updates_lock);
    for (size_t k = 0; k < nbatch && ch < nevents; k++) {
      struct listener *listener = batch_listener[k];
      u32 j = batch_slot[k];
      // Alive with updates_lock dropped: a listener in `updates` is on
      // kpoll->list, which only a holder of kpoll->lock takes it off.
      lock_acquire(&listener->lock);
      if (!listener->has_sent_update) {
        lock_release(&listener->lock);
        continue;
      }
      // Closed delivers as both CAN_READ and CAN_WRITE, so the caller finds
      // out through a real read or write.
      u8 flags = 0;
      // An object that let go of the listener nulls obj and leaves it queued;
      // it must still reach the removal below.
      bool on_obj = NULL != listener->obj;
      if (on_obj) {
        bool closed = listener->obj->ready.is_closed;
        if (closed || ((listener->flags & KEVENT_CAN_READ) &&
                       listener->obj->ready.can_read)) {
          flags |= KEVENT_CAN_READ;
        }
        if (closed || ((listener->flags & KEVENT_CAN_WRITE) &&
                       listener->obj->ready.can_write)) {
          flags |= KEVENT_CAN_WRITE;
        }
      }
      // Level-triggered unless KEVENT_EDGE_TRIGGERED: a listener leaves
      // `updates` here once no longer ready, or once delivered if edge or
      // one-shot.
      if (0 == flags || listener->oneshot ||
          (listener->flags & KEVENT_EDGE_TRIGGERED)) {
        listener->has_sent_update = false;
        kpoll_updates_remove_if(kpoll, j, listener);
      }
      if (0 == flags) {
        lock_release(&listener->lock);
        if (!on_obj) {
          kpoll_unlink_found(kpoll, listener);
        }
        continue;
      }

      struct kevent *ev = &out_batch[out_count];
      memset(ev, 0, sizeof(*ev));
      ev->mod = KEVENT_KERNEL_RETURN;
      ev->flags = flags;
      ev->od = listener->od;
      ev->object = listener->object;
      ev->object_type = listener->object_type;
      ev->identifier = listener->identifier;
      kpoll->updates_cursor = j + 1;

      bool teardown_oneshot = listener->oneshot;
      lock_release(&listener->lock);

      out_count++;
      ch++;
      if (KPOLL_COPY_BATCH == out_count) {
        err_t copied =
            kpoll_flush_out(events, ch - out_count, out_batch, out_count);
        if (ERROR_SUCCESS != copied) {
          return copied;
        }
        out_count = 0;
      }

      if (teardown_oneshot) {
        kpoll_unlink_found(kpoll, listener);
      }
    }
  }

  if (out_count > 0) {
    err_t copied =
        kpoll_flush_out(events, ch - out_count, out_batch, out_count);
    if (ERROR_SUCCESS != copied) {
      return copied;
    }
  }

  *nchanges = ch;
  return ERROR_SUCCESS;
}

static WARN_UNUSED err_t kpoll_clear(struct ubuf events, size_t nevents) {
  struct kevent zero[KPOLL_CLEAR_BATCH];
  memset(zero, 0, sizeof(zero));
  for (size_t i = 0; i < nevents; i += KPOLL_CLEAR_BATCH) {
    size_t n =
        nevents - i < KPOLL_CLEAR_BATCH ? nevents - i : KPOLL_CLEAR_BATCH;
    struct ubuf part;
    TRY(ubuf_slice(events, i * sizeof(struct kevent), n * sizeof(struct kevent),
                   &part));
    TRY(copyout(part, zero, n * sizeof(struct kevent)));
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t task_kpoll(int od, struct ubuf events, size_t nevents,
                             struct ubuf_optional nchanges, u64 *timeout_ns) {
  // Refused before any change in `events` is applied.
  TRY(ubuf_check_writable(events));
  struct object *kpoll_obj;

  GET_OD(od, &kpoll_obj);

  if (OBJECT_TYPE_KPOLL != kpoll_obj->type) {
    return ERROR_OD_HAS_NO_KPOLL;
  }

  // Pinned for the whole body: the wait loop uses it across
  // task_legacy_switch().
  if (!object_try_pin(kpoll_obj)) {
    return ERROR_INVALID_OD;
  }

  struct kpoll *kpoll = &kpoll_obj->as.kpoll;

  u64 deadline = (TIMEOUT_IPC_FOREVER == *timeout_ns)
                     ? (u64)-1
                     : timer_get_ns() + *timeout_ns;
  lock_acquire(&kpoll->lock);

  bool batch_had_failure = false;
  bool any_change = false;
  bool batch_dirty = false;

  // Copied in a batch at a time, and each batch written back as the next is
  // read: the body below leaves an iteration with `continue` at many points.
  struct kevent batch[KPOLL_COPY_BATCH];
  struct ubuf batch_slot;
  size_t batch_start = 0;
  size_t batch_length = 0;
  err_t copy_err = ERROR_SUCCESS;
  for (size_t i = 0;; i++) {
    if (i == batch_start + batch_length) {
      if (0 < batch_length && batch_dirty) {
        if (ERROR_SUCCESS !=
            (copy_err =
                 copyout(batch_slot, batch, batch_length * sizeof(*batch)))) {
          break;
        }
        batch_dirty = false;
      }
      if (i == nevents) {
        break;
      }
      batch_start = i;
      batch_length =
          nevents - i < KPOLL_COPY_BATCH ? nevents - i : KPOLL_COPY_BATCH;
      if (ERROR_SUCCESS !=
          (copy_err = ubuf_slice(events, i * sizeof(*batch),
                                 batch_length * sizeof(*batch), &batch_slot))) {
        break;
      }
      if (ERROR_SUCCESS != (copy_err = copyin(batch, batch_slot,
                                              batch_length * sizeof(*batch)))) {
        break;
      }
    }
    struct kevent *ev = &batch[i - batch_start];
    if (KEVENT_NOP_OD == ev->mod) {
      continue;
    }
    if (KEVENT_KERNEL_RETURN == ev->mod) {
      continue;
    }
    any_change = true;
    if (KEVENT_MOD_OD == ev->mod) {
      // Keeps the object alive for the notify below, which runs without
      // kpoll->lock. NULL if the od is closed.
      struct object *mod_obj = task_od_take(ev->od);
      bool notify = false;
      for (u32 j = 0;; j++) {
        struct listener *listener;
        if (!list_listener_get(&kpoll->list, j, &listener)) {
          break;
        }
        if (!listener || listener->od != ev->od ||
            listener->identifier != ev->identifier) {
          continue;
        }
        lock_acquire(&listener->lock);
        listener->flags = ev->flags;
        listener->object = ev->object;
        listener->object_type = ev->object_type;
        if (listener->obj == mod_obj) {
          notify = true;
        }
        lock_release(&listener->lock);
      }
      // A listener not yet queued would otherwise ignore readiness its new
      // flags already match until the object's next change.
      if (mod_obj) {
        lock_release(&kpoll->lock);
        if (notify) {
          object_notify_listeners(mod_obj);
        }
        object_release(mod_obj);
        lock_acquire(&kpoll->lock);
      }
    }
    // Every listener matching (od, identifier), not just the first.
    if (KEVENT_DEL_OD == ev->mod) {
      for (u32 j = 0;; j++) {
        struct listener *listener;
        if (!list_listener_get(&kpoll->list, j, &listener)) {
          break;
        }
        if (!listener || listener->od != ev->od ||
            listener->identifier != ev->identifier) {
          continue;
        }
        kpoll_unlink_listener(kpoll, j, listener);
      }
    }
    if (KEVENT_ADD_OD == ev->mod || KEVENT_ADD_ONESHOT_OD == ev->mod) {
      // Ours until registration ends, even if a sibling closes the od. A
      // last release must not run under kpoll->lock.
      struct object *obj = task_od_take(ev->od);
      if (!obj) {
        ev->mod = KEVENT_KERNEL_RETURN_INVALID_OD;
        batch_dirty = true;
        batch_had_failure = true;
        continue;
      }

      struct listener *listener =
          kmalloc_from(kpoll->payer, sizeof(struct listener));
      if (!listener) {
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_dirty = true;
        batch_had_failure = true;
        lock_release(&kpoll->lock);
        object_release(obj);
        lock_acquire(&kpoll->lock);
        continue;
      }

      lock_init(&listener->lock);
      listener->poll = kpoll;
      listener->obj = obj;
      listener->od = ev->od;
      listener->identifier = ev->identifier;
      listener->flags = ev->flags;
      listener->object = ev->object;
      listener->object_type = ev->object_type;
      listener->has_sent_update = false;
      listener->oneshot = (KEVENT_ADD_ONESHOT_OD == ev->mod);
      listener->owner = task_anchor_hold(get_current_task());
      listener->registrant = get_current_task()->process;

      u32 index;
      if (!list_listener_add(&kpoll->list, kpoll->payer, listener, &index)) {
        listener_free(listener);
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_dirty = true;
        batch_had_failure = true;
        lock_release(&kpoll->lock);
        object_release(obj);
        lock_acquire(&kpoll->lock);
        continue;
      }
      listener->list_index = index;
      // object_notify_listeners() appends to `updates` with nobody to report
      // a failure to, so it is reserved here: at most one entry per listener.
      if (!list_listener_reserve(&kpoll->updates, kpoll->payer,
                                 list_listener_capacity(&kpoll->list))) {
        list_listener_remove(&kpoll->list, index);
        listener_free(listener);
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_dirty = true;
        batch_had_failure = true;
        lock_release(&kpoll->lock);
        object_release(obj);
        lock_acquire(&kpoll->lock);
        continue;
      }
      // Still under kpoll->lock, so nobody sees the listener on kpoll->list
      // before it is on obj->listeners too.
      if (ERROR_SUCCESS != object_add_listener(obj, listener, kpoll->payer)) {
        list_listener_remove(&kpoll->list, index);
        listener_free(listener);
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_dirty = true;
        batch_had_failure = true;
        lock_release(&kpoll->lock);
        object_release(obj);
        lock_acquire(&kpoll->lock);
        continue;
      }
      lock_release(&kpoll->lock);
      object_notify_listeners(obj);
      object_release(obj);
      lock_acquire(&kpoll->lock);
      ev->mod = KEVENT_KERNEL_RETURN;
      batch_dirty = true;
    }
  }

  if (ERROR_SUCCESS != copy_err) {
    lock_release(&kpoll->lock);
    object_unpin(kpoll_obj);
    return copy_err;
  }

  if (!nchanges.present || 0 == *timeout_ns) {
    lock_release(&kpoll->lock);
    // Unpin after the release at every exit: a last reference tears down
    // listeners, which must not run under kpoll->lock.
    object_unpin(kpoll_obj);
    return batch_had_failure ? ERROR_KPOLL_PARTIAL_FAILURE : ERROR_SUCCESS;
  }

  // After the return above: this wipes the ev->mod results just written.
  err_t err = ERROR_SUCCESS;
  if (any_change) {
    err = kpoll_clear(events, nevents);
  }
  size_t c = 0;
  if (ERROR_SUCCESS == err) {
    err = kpoll_final(kpoll, events, nevents, &c);
  }
  if (ERROR_SUCCESS != err || c > 0) {
    lock_release(&kpoll->lock);
    object_unpin(kpoll_obj);
    if (ERROR_SUCCESS != err) {
      return err;
    }
    TRY(UBUF_PUT_OPTIONAL(nchanges, c));
    return batch_had_failure ? ERROR_KPOLL_PARTIAL_FAILURE : err;
  }

  get_current_task()->kpoll_deadline = deadline;
  get_current_task()->active_kpoll = kpoll;
  for (;;) {
    lock_release(&kpoll->lock);
    task_legacy_switch();
    lock_acquire(&kpoll->lock);

    err = kpoll_final(kpoll, events, nevents, &c);
    if (ERROR_SUCCESS != err || c > 0) {
      break;
    }
    if (timer_get_ns() >= deadline) {
      break;
    }
    if (task_kill_pending()) {
      break;
    }
    // Give up so the handler can run, with what is left of the timeout
    // written back as the other waits do. The changes were applied and
    // cleared from `events` above, so a re-issued call applies none twice.
    if (task_signal_claim()) {
      if (TIMEOUT_IPC_FOREVER != *timeout_ns) {
        u64 now = timer_get_ns();
        *timeout_ns = (deadline > now) ? deadline - now : 0;
      }
      err = ERROR_RESTART;
      break;
    }
  }
  get_current_task()->active_kpoll = NULL;

  lock_release(&kpoll->lock);
  object_unpin(kpoll_obj);
  if (ERROR_SUCCESS != err) {
    return err;
  }
  TRY(UBUF_PUT_OPTIONAL(nchanges, c));
  return batch_had_failure ? ERROR_KPOLL_PARTIAL_FAILURE : err;
}

void kpoll_init(struct object *obj, struct object *alloc) {
  list_listener_init(&obj->as.kpoll.list);
  list_listener_init(&obj->as.kpoll.updates);
  obj->as.kpoll.updates_cursor = 0;
  alloc_hold(alloc);
  obj->as.kpoll.payer = alloc;
}
