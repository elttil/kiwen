// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <error.h>
#include <sys/kpoll.h>
#include <task.h>
#include <timer.h>

#include <kprintf.h>

// Logs every ADD_OD/DEL_OD so a DEL against a reused od is visible.
#define KPOLL_REG_DIAG 0

DEFINE_LIST_FUNCTIONS(list_listener, struct listener *)

// Removes kpoll->updates[index] only if it still holds `listener`. Every
// caller finds an entry, drops updates_lock, does other work and re-takes
// it to remove that entry - and a concurrent notify or invalidate on
// another core may have replaced the slot in between.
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

// See include/sys/kpoll.h. Body is KEVENT_DEL_OD's per-listener teardown,
// extracted so object_release()'s OBJECT_TYPE_KPOLL case can reuse it.
void kpoll_teardown_listener(struct kpoll *kpoll, struct listener *listener) {
  if (LISTENER_MAGIC_LIVE != listener->magic) {
    kprintf("[kpoll_teardown_listener] DOUBLE TEARDOWN: kpoll=%p "
            "listener=%p magic=%p (expected %p)\n",
            (void *)kpoll, (void *)listener, (void *)listener->magic,
            (void *)LISTENER_MAGIC_LIVE);
    return;
  }
  // Every caller reaches this while the task that owns the listener still
  // holds its own open od-table reference to listener->obj - either this is
  // an explicit DEL_OD while the od is open, or it is that od's own close
  // running before the matching object_release(). That reference keeps f,
  // f->listeners_lock and f->listeners' backing array live for the whole
  // function without pinning anything here.
  //
  // A listener's teardown is tied to the lifetime of the (task, od)
  // reference it was created from, not to the watched object's global
  // lifetime - see kpoll_close_listeners_for_od().
  struct object *f = listener->obj;
  if (f) {
    lock_acquire(&f->listeners_lock);
  }
  lock_acquire(&listener->lock);
  if (f && listener->obj == f) {
    listener->poll = NULL;
    for (u32 k = 0; f->listeners; k++) {
      struct listener *l2;
      if (!list_listener_get(f->listeners, k, &l2)) {
        break;
      }
      if (!l2) {
        continue;
      }
      if (l2 == listener) {
        list_listener_remove(f->listeners, k);
      }
    }
    listener->obj = NULL;
  }

  // The kpoll->updates removal must happen inside this critical section,
  // not as a separately-locked pass. object_notify_listeners() takes
  // f->listeners_lock - already held above - before it touches
  // kpoll->updates, so holding it through both the updates removal and the
  // free below makes this atomic against a concurrent notify: either the
  // notify queued an entry before this ran (caught by the removal) or it
  // blocks until the listener is gone from f->listeners and never finds
  // it. Order matches the listener->lock-then-updates_lock nesting used
  // everywhere else.
  lock_acquire(&kpoll->updates_lock);
  for (u32 m = 0;; m++) {
    struct listener *queued;
    if (!list_listener_get(&kpoll->updates, m, &queued)) {
      break;
    }
    if (queued == listener) {
      list_listener_remove(&kpoll->updates, m);
    }
  }
  lock_release(&kpoll->updates_lock);

  listener->magic = LISTENER_MAGIC_DEAD;
  lock_release(&listener->lock);
  if (f) {
    lock_release(&f->listeners_lock);
  }
  listener_free(listener);
}

// Tears down every listener any of `task`'s open kpoll objects has
// registered against `od`. Called from task_od_close()/task_exit() before
// the matching object_release(obj), so that every reference-ending event
// - explicit DEL_OD, this od's close, or the owning kpoll's close -
// reaches teardown while the task's reference to the watched object is
// still open. That is what makes reaching into the object's
// listeners_lock here safe without pinning it.
void kpoll_close_listeners_for_od(struct process *p, int od,
                                  struct object *obj) {
  // Walks obj->listeners, the list object_add_listener() already keeps
  // of every listener watching this object, rather than scanning every
  // kpoll this task has open for an od match. The reverse scan was
  // O(open ods x listeners) on every close() syscall whether or not od was
  // ever watched; this is O(listeners actually on obj), typically zero.
  //
  // Matches on the registering process as well as od: obj->listeners can
  // hold entries from several processes, through a passed object or an
  // inherited kpoll, and closing one reference must not tear down another
  // process's live watch just because the od numbers agree.
  for (;;) {
    lock_acquire(&obj->listeners_lock);
    // The ordinary state of an object nothing ever watched.
    if (!obj->listeners) {
      lock_release(&obj->listeners_lock);
      return;
    }
    struct listener *match = NULL;
    u32 match_index = 0;
    for (u32 i = 0;; i++) {
      struct listener *listener;
      if (!list_listener_get(obj->listeners, i, &listener)) {
        break;
      }
      if (!listener || listener->od != od) {
        continue;
      }
      if (!listener->poll || listener->registrant != p) {
        continue;
      }
      match = listener;
      match_index = i;
      break;
    }
    if (!match) {
      lock_release(&obj->listeners_lock);
      return;
    }
    list_listener_remove(obj->listeners, match_index);

    // The kpoll->updates removal below has to stay inside this
    // obj->listeners_lock section, for the same reason as in
    // kpoll_teardown_listener(): a concurrent object_notify_listeners()
    // racing the removal would re-add this listener to kpoll->updates just
    // as it is about to be freed.
    lock_acquire(&match->lock);
    struct kpoll *kpoll = match->poll;
    if (kpoll) {
      lock_acquire(&kpoll->updates_lock);
      for (u32 m = 0;; m++) {
        struct listener *l2;
        if (!list_listener_get(&kpoll->updates, m, &l2)) {
          break;
        }
        if (l2 == match) {
          list_listener_remove(&kpoll->updates, m);
        }
      }
      lock_release(&kpoll->updates_lock);
    }
    match->poll = NULL;
    match->obj = NULL;
    match->magic = LISTENER_MAGIC_DEAD;
    lock_release(&match->lock);
    lock_release(&obj->listeners_lock);

    // kpoll->list is this kpoll's own registration bookkeeping, never
    // touched by object_notify_listeners() - safe to remove from
    // after releasing the locks above, same as it always was.
    if (kpoll) {
      lock_acquire(&kpoll->lock);
      for (u32 j = 0;; j++) {
        struct listener *l2;
        if (!list_listener_get(&kpoll->list, j, &l2)) {
          break;
        }
        if (l2 == match) {
          list_listener_remove(&kpoll->list, j);
          break;
        }
      }
      lock_release(&kpoll->lock);
    }
    listener_free(match);
  }
}

static WARN_UNUSED err_t kpoll_final(struct kpoll *kpoll, struct ubuf events,
                                     size_t nevents, size_t *nchanges) {
  size_t ch = 0;
  lock_acquire(&kpoll->updates_lock);
  u32 span = kpoll->updates.length;
  lock_release(&kpoll->updates_lock);
  u32 start = span ? (u32)(kpoll->updates_cursor % span) : 0;
  for (u32 n = 0; n < span && ch < nevents; n++) {
    u32 j = (start + n) % span;
    struct listener *listener = NULL;
    // A brief, standalone updates_lock: everywhere that needs both takes
    // listener->lock first.
    lock_acquire(&kpoll->updates_lock);
    bool got = list_listener_get(&kpoll->updates, j, &listener);
    lock_release(&kpoll->updates_lock);
    if (!got || !listener) {
      continue;
    }
    lock_acquire(&listener->lock);
    if (!listener->has_sent_update) {
      lock_release(&listener->lock);
      continue;
    }
    // Closed delivers as both CAN_READ and CAN_WRITE, so the caller finds
    // out through a real read or write.
    u8 flags = 0;
    // KEVENT_DEL_OD nulls obj but leaves the entry queued; it must still
    // reach the removal below.
    if (listener->obj) {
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
      continue;
    }

    struct kevent ev;
    memset(&ev, 0, sizeof(ev));
    ev.mod = KEVENT_KERNEL_RETURN;
    ev.flags = flags;
    ev.od = listener->od;
    ev.object = listener->object;
    ev.object_type = listener->object_type;
    ev.identifier = listener->identifier;
    kpoll->updates_cursor = j + 1;

    bool teardown_oneshot = listener->oneshot;
    lock_release(&listener->lock);

    // Not under listener->lock: nothing but mmu_heap_lock may be taken
    // inside a user copy.
    struct ubuf slot;
    err_t copied = ubuf_element(events, ch, sizeof(ev), &slot);
    if (ERROR_SUCCESS == copied) {
      copied = copyout(slot, &ev, sizeof(ev));
    }
    if (ERROR_SUCCESS != copied) {
      return copied;
    }
    ch++;

    if (teardown_oneshot) {
      // Torn down rather than left LIVE in kpoll->list, where an od-number
      // reuse would hand out the same, likely freed, ev.object again.
      // kpoll->lock is released first for the same AB-BA reason as
      // KEVENT_DEL_OD.
      for (u32 k = 0;; k++) {
        struct listener *candidate;
        if (!list_listener_get(&kpoll->list, k, &candidate)) {
          break;
        }
        if (candidate != listener) {
          continue;
        }
        list_listener_remove(&kpoll->list, k);
        break;
      }
      lock_release(&kpoll->lock);
      kpoll_teardown_listener(kpoll, listener);
      lock_acquire(&kpoll->lock);
    }
  }

  if (nchanges) {
    *nchanges = ch;
  }

  return ERROR_SUCCESS;
}

#define KPOLL_CLEAR_BATCH 16
#define KPOLL_COPY_BATCH 16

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
                             struct ubuf_optional nchanges, u64 timeout_ns) {
  // Refused before any change in `events` is applied.
  TRY(ubuf_check_writable(events));
  struct object *kpoll_obj;

  GET_OD(od, &kpoll_obj);

  if (OBJECT_TYPE_KPOLL != kpoll_obj->type) {
    return ERROR_OD_HAS_NO_KPOLL;
  }

  // The wait loop below keeps `kpoll` live across task_legacy_switch(),
  // so the object has to be pinned for the whole body and unpinned on
  // every exit from it.
  if (!object_try_pin(kpoll_obj)) {
    return ERROR_INVALID_OD;
  }

  struct kpoll *kpoll = &kpoll_obj->as.kpoll;

  u64 deadline = (TIMEOUT_IPC_FOREVER == timeout_ns)
                     ? (u64)-1
                     : timer_get_ns() + timeout_ns;
  lock_acquire(&kpoll->lock);

  // Set the moment any ADD_OD/ADD_ONESHOT_OD below fails, which turns the
  // return value into ERROR_KPOLL_PARTIAL_FAILURE rather than a plain
  // success that would hide it. See error.h for how a caller finds out
  // which events.
  bool batch_had_failure = false;

  // Copied in a batch at a time, and each batch written back as the next is
  // read: the body below leaves an iteration with `continue` at many points.
  struct kevent batch[KPOLL_COPY_BATCH];
  struct ubuf batch_slot;
  size_t batch_start = 0;
  size_t batch_length = 0;
  err_t copy_err = ERROR_SUCCESS;
  for (size_t i = 0;; i++) {
    if (i == batch_start + batch_length) {
      if (0 < batch_length &&
          ERROR_SUCCESS !=
              (copy_err =
                   copyout(batch_slot, batch, batch_length * sizeof(*batch)))) {
        break;
      }
      if (i == nevents) {
        break;
      }
      batch_start = i;
      batch_length =
          nevents - i < KPOLL_COPY_BATCH ? nevents - i : KPOLL_COPY_BATCH;
      if (ERROR_SUCCESS != (copy_err = ubuf_slice(events, i * sizeof(*batch),
                                                  batch_length * sizeof(*batch),
                                                  &batch_slot)) ||
          ERROR_SUCCESS != (copy_err = copyin(batch, batch_slot,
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
    if (KEVENT_MOD_OD == ev->mod) {
      struct object *mod_obj = NULL;
      for (u32 j = 0;; j++) {
        struct listener *listener;
        if (!list_listener_get(&kpoll->list, j, &listener)) {
          break;
        }
        if (!listener || listener->od != ev->od ||
            listener->identifier != ev->identifier) {
          continue;
        }
        if (KPOLL_REG_DIAG) {
          kprintf("[kpoll] DEL pid=%lu od=%lu id=%lu obj=%p sent=%d\n",
                  (unsigned long)get_current_task()->tid, (unsigned long)ev->od,
                  (unsigned long)ev->identifier, (void *)listener->obj,
                  (int)listener->has_sent_update);
        }
        mod_obj = listener->obj;
        listener->flags = ev->flags;
        listener->object = ev->object;
        listener->object_type = ev->object_type;
        continue;
      }
      // A listener not yet queued would otherwise ignore readiness its new
      // flags already match until the object's next change.
      if (mod_obj) {
        lock_release(&kpoll->lock);
        object_notify_listeners(mod_obj);
        lock_acquire(&kpoll->lock);
      }
    }
    // No `break` after a match: tears down every listener matching (od,
    // identifier), not just the first. The match is scoped to both, so a
    // caller using a distinct identifier per registration gets
    // single-listener removal, and one leaving identifier at its zeroed
    // default gets od-wide removal.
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
        if (KPOLL_REG_DIAG) {
          kprintf("[kpoll] DEL pid=%lu od=%lu id=%lu obj=%p sent=%d\n",
                  (unsigned long)get_current_task()->tid, (unsigned long)ev->od,
                  (unsigned long)ev->identifier, (void *)listener->obj,
                  (int)listener->has_sent_update);
        }
        // kpoll->list is this kpoll's own state, still protected by
        // kpoll->lock (held here) same as always.
        list_listener_remove(&kpoll->list, j);
        // Release kpoll->lock before kpoll_teardown_listener() touches
        // listener->lock/obj->listeners_lock. object_notify_listeners()
        // acquires them in the opposite order (obj->listeners_lock ->
        // listener->lock -> poll->lock), so holding kpoll->lock across
        // this deadlocks against a concurrent notify. KEVENT_ADD_OD below
        // follows the same release-before-nest pattern.
        lock_release(&kpoll->lock);
        kpoll_teardown_listener(kpoll, listener);
        lock_acquire(&kpoll->lock);
      }
    }
    if (KEVENT_ADD_OD == ev->mod || KEVENT_ADD_ONESHOT_OD == ev->mod) {
      // Ours until registration ends, even if a sibling closes the od. A
      // last release must not run under kpoll->lock.
      struct object *obj = task_od_take(ev->od);
      if (!obj) {
        ev->mod = KEVENT_KERNEL_RETURN_INVALID_OD;
        batch_had_failure = true;
        continue;
      }

      struct listener *listener =
          kmalloc_from(kpoll->payer, sizeof(struct listener));
      if (!listener) {
        // Same shape as the lookup failure just above: drop this one
        // kevent rather than crashing the whole kernel over one
        // allocation this loop can't satisfy right now.
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_had_failure = true;
        lock_release(&kpoll->lock);
        object_release(obj);
        lock_acquire(&kpoll->lock);
        continue;
      }

      lock_release(&listener->lock);

      // Temporary diagnostic: whether this exact (od, identifier) pair is
      // already claimed by a LIVE listener as a new one is registered on
      // it, which would mean the previous listener was never torn down.
      // Keyed on identifier too - two listeners legitimately coexisting on
      // one od with different identifiers is not this bug.
      {
        struct task *cur = get_current_task();
        if (cur && sv_eq(cur->process->program_name, C_TO_SV("newhttpd"))) {
          for (u32 pi = 0;; pi++) {
            struct listener *prior;
            if (!list_listener_get(&kpoll->list, pi, &prior)) {
              break;
            }
            if (!prior || prior == listener) {
              continue;
            }
            if (prior->od == ev->od && prior->identifier == ev->identifier &&
                LISTENER_MAGIC_LIVE == prior->magic) {
              kprintf("[kpoll ADD_OD] STALE LISTENER STILL LIVE: od=%d "
                      "prior_listener=%p prior_object=%p "
                      "prior_object_type=%u new_object=%p "
                      "new_object_type=%u\n",
                      ev->od, (void *)prior, prior->object,
                      (unsigned)prior->object_type, ev->object,
                      (unsigned)ev->object_type);
            }
          }
        }
      }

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
      listener->magic = LISTENER_MAGIC_LIVE;
      listener->registrant = get_current_task()->process;

      if (!list_listener_add(&kpoll->list, kpoll->payer, listener, NULL)) {
        // Not yet registered with the object below, so there's
        // nothing else to unwind - just drop the allocation.
        listener_free(listener);
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_had_failure = true;
        lock_release(&kpoll->lock);
        object_release(obj);
        lock_acquire(&kpoll->lock);
        continue;
      }
      // The updates list is grown to match the watch list here, where a
      // refusal is an answer this kevent can carry, because the place it
      // is appended to cannot report one: object_notify_listeners() runs
      // off a readiness edge with no caller to fail. An update dropped
      // there is a listener that fired and will never be reported - a
      // wedged kpoll, not a visible error.
      //
      // Matching capacity is enough rather than a count: has_sent_update
      // keeps a listener out of `updates` while it already has an entry
      // there, so updates holds at most one per live listener and a watch
      // list of this capacity cannot produce more.
      if (!list_listener_reserve(&kpoll->updates, kpoll->payer,
                                 list_listener_capacity(&kpoll->list))) {
        for (u32 j = 0;; j++) {
          struct listener *l;
          if (!list_listener_get(&kpoll->list, j, &l)) {
            break;
          }
          if (l == listener) {
            list_listener_remove(&kpoll->list, j);
            break;
          }
        }
        listener_free(listener);
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_had_failure = true;
        lock_release(&kpoll->lock);
        object_release(obj);
        lock_acquire(&kpoll->lock);
        continue;
      }
      struct object *payer = kpoll->payer;
      lock_release(&kpoll->lock);
      err_t added = object_add_listener(obj, listener, payer);
      object_release(obj);
      if (ERROR_SUCCESS != added) {
        // In kpoll->list but never registered with the object - find it by
        // pointer identity and remove it before freeing, or it sits there
        // forever as an entry nothing delivers or cleans up.
        lock_acquire(&kpoll->lock);
        for (u32 j = 0;; j++) {
          struct listener *candidate;
          if (!list_listener_get(&kpoll->list, j, &candidate)) {
            break;
          }
          if (candidate != listener) {
            continue;
          }
          list_listener_remove(&kpoll->list, j);
          break;
        }
        listener_free(listener);
        ev->mod = KEVENT_KERNEL_RETURN_OOM;
        batch_had_failure = true;
        continue;
      }
      lock_acquire(&kpoll->lock);
      if (KPOLL_REG_DIAG) {
        kprintf("[kpoll] ADD pid=%lu od=%lu id=%lu obj=%p\n",
                (unsigned long)get_current_task()->tid, (unsigned long)ev->od,
                (unsigned long)ev->identifier, (void *)obj);
      }
      ev->mod = KEVENT_KERNEL_RETURN;
    }
  }

  if (ERROR_SUCCESS != copy_err) {
    lock_release(&kpoll->lock);
    object_unpin(kpoll_obj);
    return copy_err;
  }

  if (!nchanges.present || 0 == timeout_ns) {
    lock_release(&kpoll->lock);
    // Unpin after the release, here and at every other exit: a last
    // reference runs kpoll_teardown_listener() for everything still
    // registered, which must not run with kpoll->lock held.
    object_unpin(kpoll_obj);
    return batch_had_failure ? ERROR_KPOLL_PARTIAL_FAILURE : ERROR_SUCCESS;
  }

  // After the batch_had_failure early return, not before: this would
  // otherwise wipe every ev->mod the same call just wrote
  // (KEVENT_KERNEL_RETURN/_OOM/_INVALID_OD). Every caller passes a
  // dedicated, registration-free events buffer here.
  err_t err = kpoll_clear(events, nevents);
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
  // Always yield at least once per attempt, and retry kpoll_final() fresh
  // after every yield. kpoll_final()'s per-od dedup can leave a listener
  // in kpoll->updates, deliberately deferred to the next call, which looks
  // exactly like a non-empty ready list and stays that way until something
  // else changes. Yielding only when updates is empty therefore returns to
  // userland with nevents=0 without ever sleeping, and the caller's loop
  // spins.
  // Temporary diagnostic (listener-wake/scheduling investigation):
  // whether this yield gets picked back up promptly or sits starved past
  // the caller's own timeout. Gated on program_name to bound the volume.
  struct sv diag_name = get_current_task()->process->program_name;
  bool diag = sv_eq(diag_name, C_TO_SV("httpd"));
  u64 diag_loop_start_ms = diag ? timer_get_ms() : 0;
  int diag_yields = 0;
  u64 diag_max_gap_ms = 0;
  for (;;) {
    u64 diag_before_yield_ms = diag ? timer_get_ms() : 0;
    lock_release(&kpoll->lock);
    task_legacy_switch();
    __asm__("cli");
    lock_acquire(&kpoll->lock);
    if (diag) {
      u64 gap = timer_get_ms() - diag_before_yield_ms;
      if (gap > diag_max_gap_ms) {
        diag_max_gap_ms = gap;
      }
      diag_yields++;
    }

    err = kpoll_final(kpoll, events, nevents, &c);
    if (ERROR_SUCCESS != err || c > 0) {
      break;
    }
    if (timer_get_ns() >= deadline) {
      break;
    }
    // Leave with whatever is ready, which may be nothing, so the handler
    // can run. Zero events is an ordinary outcome here - it is what a
    // timeout does - so every caller already handles it, and no
    // ERROR_RESTART is needed.
    if (task_kill_pending() || task_signal_claim()) {
      break;
    }
  }
  if (diag) {
    u64 total_ms = timer_get_ms() - diag_loop_start_ms;
    if (total_ms > 100 || diag_max_gap_ms > 100) {
      kprintf("[kpoll DIAG] httpd wait loop: total=%lums yields=%d "
              "max_single_yield_gap=%lums requested_timeout=%luns c=%lu\n",
              (unsigned long)total_ms, diag_yields,
              (unsigned long)diag_max_gap_ms, (unsigned long)timeout_ns,
              (unsigned long)c);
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

// struct kpoll lives inline in the object's union, so this can no longer
// fail and has nothing to report back.
void kpoll_init(struct object *obj, struct object *alloc) {
  list_listener_init(&obj->as.kpoll.list);
  list_listener_init(&obj->as.kpoll.updates);
  obj->as.kpoll.updates_cursor = 0;
  alloc_hold(alloc);
  obj->as.kpoll.payer = alloc;
}
