// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <atomic.h>
#include <channel.h>
#include <dma.h>
#include <drivers/framebuffer.h>
#include <error.h>
#include <irq.h>
#include <kmalloc.h>
#include <kprintf.h>
#include <log.h>
#include <mmio.h>
#include <object.h>
#include <pci.h>
#include <shm.h>
#include <string.h>
#include <syscalls.h>
#include <task.h>
#include <timer.h>

// Per-call close tracing. object_release() runs on essentially every IPC
// round trip's private reply channel, so at normal verbosity this is the
// most frequent line in any boot log.
#define OBJECT_VERBOSE_LOGGING 0

static u32 live_object_count = 0;

// Static because kmalloc draws on it before anything could allocate it.
struct object kernel_allocator = {
    .type = OBJECT_TYPE_ALLOCATOR,
    .as.allocator =
        {
            .tier = ALLOC_TIER_BEST_EFFORT,
            .virtual_limit = ALLOC_NO_LIMIT,
            .resident_limit = ALLOC_NO_LIMIT,
        },
    .references = 1,
};

u64 object_live_count(void) {
  return atomic_load_u32(&live_object_count);
}

static size_t object_size(enum object_type type) {
  switch (type) {
  case OBJECT_TYPE_CHANNEL_READER:
  case OBJECT_TYPE_CHANNEL_WRITER:
    return OBJECT_SIZE(channel);
  case OBJECT_TYPE_KPOLL:
    return OBJECT_SIZE(kpoll);
  case OBJECT_TYPE_IO_PORT:
    return OBJECT_SIZE(io_port);
  case OBJECT_TYPE_DMA:
    return OBJECT_SIZE(dma);
  case OBJECT_TYPE_MMIO:
    return OBJECT_SIZE(mmio);
  case OBJECT_TYPE_IRQ:
    return OBJECT_SIZE(irq);
  case OBJECT_TYPE_FRAMEBUFFER:
    return OBJECT_SIZE(framebuffer);
  case OBJECT_TYPE_PROCESS:
    return OBJECT_SIZE(process);
  case OBJECT_TYPE_ALLOCATOR:
    return OBJECT_SIZE(allocator);
  case OBJECT_TYPE_PCI_FUNCTION:
    return OBJECT_SIZE(pci);
  case OBJECT_TYPE_SHM:
    return OBJECT_SIZE(shm);
  case OBJECT_TYPE_THREAD:
    return OBJECT_SIZE(thread);
  case OBJECT_TYPE_PROCESS_GROUP:
    return OBJECT_SIZE(group);
  case OBJECT_TYPE_NONE:
  case OBJECT_TYPE_SYSTEM_INFO:
  case OBJECT_TYPE_PCI_BUS:
  case OBJECT_TYPE_ADJTIME:
    return offsetof(struct object, as);
  default:
    break;
  }
  klog(LOG_ERROR, "Invalid object type: %u", type);
  sa_assert_check(0);
}

struct object *object_allocate(struct object *alloc, enum object_type type) {
  struct object *obj = kmalloc_from(alloc, object_size(type));
  if (!obj) {
    return NULL;
  }
  object_init(obj, type);
  return obj;
}

void object_init(struct object *obj, enum object_type type) {
  memset(obj, 0, object_size(type));
  obj->type = type;
  atomic_store_u32(&obj->references, 1);
  lock_release(&obj->listeners_lock);
  atomic_fetch_add_u32(&live_object_count, 1);
}

void object_add_waiter(struct object *obj, struct task *t) {
  lock_acquire(&obj->listeners_lock);
  obj->waiters++;
  obj->waiter = t;
  lock_release(&obj->listeners_lock);
}

void object_remove_waiter(struct object *obj, struct task *t) {
  lock_acquire(&obj->listeners_lock);
  obj->waiters--;
  if (obj->waiter == t) {
    obj->waiter = NULL;
  }
  lock_release(&obj->listeners_lock);
}

// Under listeners_lock, after the ready flag rose.
static int waiter_wake_target(struct object *obj) {
  if (0 == obj->waiters) {
    return TASK_WAKE_NONE;
  }
  if (1 < obj->waiters || !obj->waiter) {
    return TASK_WAKE_ALL;
  }
  return task_wake_target(obj->waiter);
}

// True if it credited a task waiting in kpoll, which then wants a core
// looking at the task list.
static void notify_listeners(struct object *obj) {
  bool wake_any = false;
  u64 wake_cores = 0;
  lock_acquire(&obj->listeners_lock);
  struct list_listener_ctx *listeners = obj->listeners;
  if (!listeners) {
    lock_release(&obj->listeners_lock);
    return;
  }
  // Temporary diagnostic: obj->listeners showing a nonzero length with a
  // NULL items array, or a length past its capacity. Logs the field values
  // rather than treating it as "no listeners".
  if (((!listeners->items || !listeners->used) && 0 != listeners->length) ||
      listeners->length > listeners->capacity) {
    kprintf("[object_notify_listeners] CORRUPT LIST: obj=%p type=%d "
            "references=%u listeners.items=%p listeners.used=%p "
            "length=%u capacity=%u entries=%u\n",
            (void *)obj, (int)obj->type, obj->references,
            (void *)listeners->items, (void *)listeners->used,
            listeners->length, listeners->capacity, listeners->entries);
    lock_release(&obj->listeners_lock);
    return;
  }
  for (u32 i = 0;; i++) {
    struct listener *listener;
    if (!list_listener_get(listeners, i, &listener)) {
      break;
    }
    if (!listener) {
      continue;
    }
    // is_closed folds into both read and write readiness instead of being
    // a separate event a listener has to ask for: once the peer is gone
    // there is nothing left to wait for, so any listener wakes and finds
    // out through its next real recv or send, which is what returns
    // ERROR_IPC_CHANNEL_CLOSED. An out-of-band notification could race
    // ahead of still-unread queued data.
    bool closed = obj->ready.is_closed;
    bool update_read =
        closed || ((KEVENT_CAN_READ & listener->flags) && obj->ready.can_read);
    bool update_write = closed || ((KEVENT_CAN_WRITE & listener->flags) &&
                                   obj->ready.can_write);

    if (!(update_read || update_write)) {
      continue;
    }

    lock_acquire(&listener->lock);
    // Under listener->lock: kpoll_final() reads ready and clears this flag
    // under the same lock, so an unlocked check can skip a listener it is
    // about to drop from updates.
    if (listener->has_sent_update) {
      lock_release(&listener->lock);
      continue;
    }

    struct kpoll *poll = listener->poll;
    if (!poll) {
      // TODO: Deallocate the listener at this point.
      lock_release(&listener->lock);
      continue;
    }

    lock_acquire(&poll->updates_lock);

    // Cannot fail: kpoll() reserved this list to the watch list's capacity
    // when the listener was registered, and has_sent_update above means at
    // most one entry per listener is ever outstanding. Checked rather than
    // discarded, which is what it used to be - a refusal here is a
    // listener that fired and will never be reported, so it has to be
    // loud. Outside the assert, which must not carry the side effect.
    bool queued = list_listener_add(&poll->updates, NULL, listener, NULL);
    sa_assert_check(queued);
    sa_assert_check(0 != list_listener_num_entries(&poll->updates));

    lock_release(&poll->updates_lock);

    listener->has_sent_update = true;

    // Credit the task that owns this listener (listener->owner, set at
    // ADD_OD time), not whichever task happens to be inside kpoll() on
    // this poll right now.
    //
    // Gated on has_sent_update going false -> true - the `continue` above -
    // rather than on an obj->ready transition. An object-wide can_read
    // edge is the wrong granularity: a channel that takes a second write
    // before its reader drains the first keeps can_read true throughout,
    // so that edge never fires again and later arrivals go uncredited.
    struct task_anchor *owner = listener->owner;
    lock_acquire(&owner->lock);
    if (owner->task) {
      int target = task_wake_target(owner->task);
      if (TASK_WAKE_ANY == target) {
        task_add_wake_hint(owner->task);
        wake_any = true;
      } else if (0 <= target) {
        wake_cores |= 1ull << target;
      }
    }
    lock_release(&owner->lock);

    lock_release(&listener->lock);
  }
  lock_release(&obj->listeners_lock);

  // After both locks are dropped: a poked core re-enters the scheduler
  // immediately and would otherwise spin on them.
  if (wake_any) {
    task_wake(TASK_WAKE_ANY);
  }
  for (int c = 0; c < 64; c++) {
    if (wake_cores & (1ull << c)) {
      task_wake(c);
    }
  }
}

void object_notify_listeners(struct object *obj) {
  notify_listeners(obj);
}

WARN_UNUSED err_t object_add_listener(struct object *obj,
                                      struct listener *listener,
                                      struct object *alloc) {
  lock_acquire(&obj->listeners_lock);
  if (!obj->listeners) {
    obj->listeners = kmalloc_from(alloc, sizeof(*obj->listeners));
    if (obj->listeners) {
      list_listener_init(obj->listeners);
    }
  }
  bool added = obj->listeners &&
               list_listener_add(obj->listeners, alloc, listener, NULL);
  lock_release(&obj->listeners_lock);
  if (!added) {
    return ERROR_NO_MEMORY;
  }

  object_notify_listeners(obj);

  return ERROR_SUCCESS;
}

// obj->ready.* is read everywhere else only under obj->listeners_lock or
// listener->lock, never bare, so these setters take the lock too - a bare
// write is not reliably visible to another core's kpoll() in any bounded
// time. Each releases it before calling object_notify_listeners(), which
// re-acquires it and is not reentrant-safe against its own lock.
// A rising edge can end a wait.obj wait, which no listener stands for, so a
// rise also wakes the core a task blocked on obj is parked on.
void object_notify_can_read(struct object *obj, bool can_read) {
  lock_acquire(&obj->listeners_lock);
  bool rose = can_read && !obj->ready.can_read;
  obj->ready.can_read = can_read;
  int target = rose ? waiter_wake_target(obj) : TASK_WAKE_NONE;
  lock_release(&obj->listeners_lock);
  if (!can_read) {
    return;
  }
  notify_listeners(obj);
  task_wake(target);
}

void object_notify_can_write(struct object *obj, bool can_write) {
  lock_acquire(&obj->listeners_lock);
  bool rose = can_write && !obj->ready.can_write;
  obj->ready.can_write = can_write;
  int target = rose ? waiter_wake_target(obj) : TASK_WAKE_NONE;
  lock_release(&obj->listeners_lock);
  if (!can_write) {
    return;
  }
  notify_listeners(obj);
  task_wake(target);
}

void object_notify_is_closed(struct object *obj) {
  lock_acquire(&obj->listeners_lock);
  bool rose = !obj->ready.is_closed;
  obj->ready.is_closed = true;
  int target = rose ? waiter_wake_target(obj) : TASK_WAKE_NONE;
  lock_release(&obj->listeners_lock);
  notify_listeners(obj);
  task_wake(target);
}

// TIMEOUT_IPC_DEFAULT asks the object; anything else is taken as
// given. See include/syscalls.h for why this is resolved exactly once
// rather than on every attempt.
static u64 object_resolve_timeout(const struct object *obj, u64 timeout) {
  return (TIMEOUT_IPC_DEFAULT == timeout) ? object_timeout(obj) : timeout;
}

static bool object_is_channel_end(const struct object *obj) {
  return OBJECT_TYPE_CHANNEL_READER == obj->type ||
         OBJECT_TYPE_CHANNEL_WRITER == obj->type;
}

#define NS_PER_MS 1000000ULL

void object_set_timeout(struct object *obj, u64 ns) {
  if (!object_is_channel_end(obj)) {
    return;
  }
  if (TIMEOUT_IPC_FOREVER == ns) {
    obj->as.channel.timeout_ms = OBJECT_TIMEOUT_FOREVER_MS;
    return;
  }
  u64 ms = (ns + NS_PER_MS - 1) / NS_PER_MS;
  obj->as.channel.timeout_ms = (ms < OBJECT_TIMEOUT_FOREVER_MS)
                                   ? (u32)ms
                                   : OBJECT_TIMEOUT_FOREVER_MS - 1;
}

u64 object_timeout(const struct object *obj) {
  if (!object_is_channel_end(obj) ||
      OBJECT_TIMEOUT_FOREVER_MS == obj->as.channel.timeout_ms) {
    return TIMEOUT_IPC_FOREVER;
  }
  return (u64)obj->as.channel.timeout_ms * NS_PER_MS;
}

// What is left of `deadline`, saturating at zero and never rounding up.
// TIMEOUT_IPC_FOREVER passes through untouched: it is the one value that
// must not decrease, or an unbounded wait quietly becomes a finite one.
static u64 object_timeout_remaining(u64 deadline) {
  if (TIMEOUT_IPC_FOREVER == deadline) {
    return TIMEOUT_IPC_FOREVER;
  }
  u64 now = timer_get_ns();
  return (deadline > now) ? deadline - now : 0;
}

static u64 object_deadline_from(u64 remaining) {
  return (TIMEOUT_IPC_FOREVER == remaining) ? TIMEOUT_IPC_FOREVER
                                            : timer_get_ns() + remaining;
}

WARN_UNUSED err_t object_ipc_send(struct object *obj, struct ubuf buffer,
                                  struct object *const *objects,
                                  u32 object_count, size_t *rc, u64 *timeout) {
  if (!obj) {
    return ERROR_INVALID_OD;
  }
  if (OBJECT_TYPE_CHANNEL_WRITER != obj->type) {
    return ERROR_OD_HAS_NO_IPC_SEND;
  }

  u64 remaining = object_resolve_timeout(obj, *timeout);
  err_t err = channel_ipc_send(obj, buffer, objects, object_count, rc);
  if (0 == remaining) {
    *timeout = 0;
    return err;
  }

  u64 deadline = object_deadline_from(remaining);
  for (; ERROR_WRITE_WOULD_BLOCK == err;) {
    // A task on its way out does not wait out the full timeout: it is no
    // longer halted, so this loop would hold a core for all of it, and the
    // peer it waits on is very often whatever asked it to die.
    // syscall_handler() ends it the moment this returns.
    if (task_kill_pending() || 0 == object_timeout_remaining(deadline)) {
      *timeout = object_timeout_remaining(deadline);
      return ERROR_TIMEOUT;
    }
    // Give up so the handler can run, with what is left of the timeout
    // written back - libc re-issues this call verbatim after sigreturn,
    // and the shorter deadline is what stops a stream of signals from
    // keeping the wait alive forever.
    if (task_signal_claim()) {
      *timeout = object_timeout_remaining(deadline);
      return ERROR_RESTART;
    }
    task_set_wait(obj, TASK_WAIT_WRITE, deadline);
    err = channel_ipc_send(obj, buffer, objects, object_count, rc);
  }
  *timeout = object_timeout_remaining(deadline);
  return err;
}

WARN_UNUSED err_t object_ipc_recv(struct object *obj, struct ubuf buffer,
                                  size_t *rc, struct object **out_objects,
                                  u32 capacity, u32 *out_count, u64 *timeout) {
  if (!obj) {
    return ERROR_INVALID_OD;
  }
  if (OBJECT_TYPE_CHANNEL_READER != obj->type) {
    return ERROR_OD_HAS_NO_IPC_RECV;
  }

  u64 remaining = object_resolve_timeout(obj, *timeout);
  err_t err =
      channel_ipc_recv(obj, buffer, rc, out_objects, capacity, out_count);
  if (0 == remaining) {
    *timeout = 0;
    return err;
  }

  u64 deadline = object_deadline_from(remaining);
  for (; ERROR_READ_WOULD_BLOCK == err;) {
    if (task_kill_pending() || 0 == object_timeout_remaining(deadline)) {
      *timeout = object_timeout_remaining(deadline);
      return ERROR_TIMEOUT;
    }
    // Give up so the handler can run, with what is left of the timeout
    // written back - libc re-issues this call verbatim after sigreturn,
    // and the shorter deadline is what stops a stream of signals from
    // keeping the wait alive forever.
    if (task_signal_claim()) {
      *timeout = object_timeout_remaining(deadline);
      return ERROR_RESTART;
    }
    task_set_wait(obj, TASK_WAIT_READ, deadline);
    err = channel_ipc_recv(obj, buffer, rc, out_objects, capacity, out_count);
  }
  *timeout = object_timeout_remaining(deadline);
  return err;
}

// A successful mmap takes a real reference on `obj`, the same `references`
// count an od-table entry uses: a mapping keeps the object, and whatever
// physical memory it owns, alive independently of its od number. Without
// it, closing the od that was mmap()'d - normal once the mapping is all a
// caller needs - runs the object's ->close and frees the backing frames
// out from under a live mapping. raw_task_munmap() is the matching
// release: it calls object_release() rather than freeing frames itself for
// any od-backed mapping.
// `out_mapped` is how much really went in, which is not always `length`: a
// DMA object is an all-or-nothing region whose size the caller may not
// know. task_mmap() records that, not the request.
WARN_UNUSED err_t object_mmap(struct object *obj, void *addr, size_t length,
                              int prot, int flags, size_t offset,
                              size_t *out_mapped, void **out) {
  if (!obj) {
    return ERROR_INVALID_OD;
  }
  err_t err;
  switch (obj->type) {
  case OBJECT_TYPE_DMA:
    err = dma_mmap(obj, addr, length, prot, flags, offset, out_mapped, out);
    break;
  case OBJECT_TYPE_MMIO:
    err = mmio_mmap(obj, addr, length, prot, flags, offset, out_mapped, out);
    break;
  case OBJECT_TYPE_FRAMEBUFFER:
    err = framebuffer_mmap(obj, addr, length, prot, flags, offset, out_mapped,
                           out);
    break;
  case OBJECT_TYPE_SHM:
    err = shm_mmap(obj, addr, length, prot, flags, offset, out_mapped, out);
    break;
  case OBJECT_TYPE_NONE:
  case OBJECT_TYPE_CHANNEL_READER:
  case OBJECT_TYPE_CHANNEL_WRITER:
  case OBJECT_TYPE_KPOLL:
  case OBJECT_TYPE_IO_PORT:
  case OBJECT_TYPE_IRQ:
  case OBJECT_TYPE_PROCESS:
  case OBJECT_TYPE_THREAD:
  case OBJECT_TYPE_PROCESS_GROUP:
  case OBJECT_TYPE_ALLOCATOR:
  case OBJECT_TYPE_SYSTEM_INFO:
  case OBJECT_TYPE_PCI_BUS:
  case OBJECT_TYPE_PCI_FUNCTION:
  case OBJECT_TYPE_ADJTIME:
    return ERROR_OD_HAS_NO_MMAP;
  default:
    klog(LOG_ERROR, "Invalid object type: %u", obj->type);
    sa_assert_check(0);
    return ERROR_OD_HAS_NO_MMAP;
  }
  if (ERROR_SUCCESS == err) {
    atomic_fetch_add_u32(&obj->references, 1);
  }
  return err;
}

// struct listener's contract is that poll and obj are NULL before they are
// freed. Freeing obj->listeners' backing array and then obj itself would
// leave the other side of each listener intact: whichever kpoll set still
// holds that struct listener* in its `updates` list, with listener->obj
// pointing at the object about to be freed, so the next kpoll_final()
// dereferences it. This walks every listener still registered on this
// object, removes it from its owning kpoll's `updates` queue and nulls
// listener->obj.
static void object_invalidate_listeners(struct object *obj) {
  lock_acquire(&obj->listeners_lock);
  for (u32 i = 0; obj->listeners; i++) {
    struct listener *listener;
    if (!list_listener_get(obj->listeners, i, &listener)) {
      break;
    }
    if (!listener) {
      continue;
    }
    lock_acquire(&listener->lock);
    struct kpoll *poll = listener->poll;
    if (poll) {
      lock_acquire(&poll->updates_lock);
      for (u32 k = 0;; k++) {
        struct listener *queued;
        if (!list_listener_get(&poll->updates, k, &queued)) {
          break;
        }
        if (queued == listener) {
          list_listener_remove(&poll->updates, k);
        }
      }
      lock_release(&poll->updates_lock);
    }
    listener->obj = NULL;
    lock_release(&listener->lock);
  }
  lock_release(&obj->listeners_lock);
}

// Takes an extra, temporary reference on `obj`, but only if it is not
// already committed to teardown - returns false if references is already
// 0. An atomic increment alone is not enough: "read references, then
// conditionally increment" is check-then-act, and a concurrent
// object_release() can decrement in the gap. obj->listeners_lock makes both
// sequences indivisible against each other, so a pin either sees
// references > 0 and safely extends the lifetime - forcing whichever
// decrement runs last to be the one that frees - or sees 0 and backs off
// rather than resurrecting an object already mid-teardown.
bool object_try_pin(struct object *obj) {
  lock_acquire(&obj->listeners_lock);
  bool ok = atomic_load_u32(&obj->references) > 0;
  if (ok) {
    atomic_fetch_add_u32(&obj->references, 1);
  }
  lock_release(&obj->listeners_lock);
  return ok;
}

static struct object *derived_device(struct object *obj) {
  switch (obj->type) {
  case OBJECT_TYPE_IO_PORT:
    return obj->as.io_port.device;
  case OBJECT_TYPE_MMIO:
    return obj->as.mmio.device;
  case OBJECT_TYPE_IRQ:
    return obj->as.irq.device;
  case OBJECT_TYPE_DMA: // dma_close() orders its own
  case OBJECT_TYPE_SHM:
  case OBJECT_TYPE_NONE:
  case OBJECT_TYPE_CHANNEL_READER:
  case OBJECT_TYPE_CHANNEL_WRITER:
  case OBJECT_TYPE_KPOLL:
  case OBJECT_TYPE_FRAMEBUFFER:
  case OBJECT_TYPE_PROCESS:
  case OBJECT_TYPE_THREAD:
  case OBJECT_TYPE_PROCESS_GROUP:
  case OBJECT_TYPE_ALLOCATOR:
  case OBJECT_TYPE_SYSTEM_INFO:
  case OBJECT_TYPE_PCI_BUS:
  case OBJECT_TYPE_PCI_FUNCTION:
  case OBJECT_TYPE_ADJTIME:
    return NULL;
  default:
    break;
  }
  klog(LOG_ERROR, "Invalid object type: %u", obj->type);
  sa_assert_check(0);
  return NULL;
}

void object_release(struct object *obj) {
  lock_acquire(&obj->listeners_lock);
  sa_assert_check(0 != atomic_load_u32(&obj->references));
  u32 prior = atomic_fetch_sub_u32(&obj->references, 1);
#if OBJECT_VERBOSE_LOGGING
  kprintf("[object] object_release: %p references now %u\n", (void *)obj,
          prior - 1);
#endif
  bool should_free = (1 == prior);
  lock_release(&obj->listeners_lock);
  if (!should_free) {
    return;
  }

  // Before the device goes: pci_function_close() frees MSI vectors, which
  // no subscriber may still be on.
  if (OBJECT_TYPE_IRQ == obj->type) {
    irq_close(obj);
  }
  struct object *device = derived_device(obj);
  if (device) {
    object_release(device);
  }
  bool channel_end = OBJECT_TYPE_CHANNEL_READER == obj->type ||
                     OBJECT_TYPE_CHANNEL_WRITER == obj->type;
  // Before the listeners go: the peer notifies this end until it is unlinked.
  if (channel_end) {
    channel_close(obj);
  }
  object_invalidate_listeners(obj);

  switch (obj->type) {
  case OBJECT_TYPE_CHANNEL_READER:
  case OBJECT_TYPE_CHANNEL_WRITER:
    break;
  case OBJECT_TYPE_DMA:
    dma_close(obj);
    break;
  case OBJECT_TYPE_SHM:
    shm_close(obj);
    break;
  case OBJECT_TYPE_KPOLL:
    // kpoll.list/updates are this kpoll's own lists - what it watches and
    // what is ready for it - not obj->listeners' record of who watches
    // this object.
    //
    // Freeing their backing arrays is not enough: every live entry in
    // kpoll.list is a struct listener* also sitting in some external
    // object's obj->listeners, with ->poll pointing back into this kpoll.
    // Without unregistering each one, those objects are left holding a
    // listener whose ->poll dangles into memory about to be kfree()d. This
    // runs the same teardown KEVENT_DEL_OD does, for all of them.
    for (u32 i = 0; i < obj->as.kpoll.list.length; i++) {
      struct listener *listener;
      if (!list_listener_get(&obj->as.kpoll.list, i, &listener) || !listener) {
        continue;
      }
      list_listener_remove(&obj->as.kpoll.list, i);
      kpoll_teardown_listener(&obj->as.kpoll, listener);
    }
    list_listener_free(&obj->as.kpoll.list);
    list_listener_free(&obj->as.kpoll.updates);
    alloc_release(obj->as.kpoll.payer);
    break;
  case OBJECT_TYPE_ALLOCATOR:
    alloc_object_released(obj);
    break;
  case OBJECT_TYPE_PCI_FUNCTION:
    pci_function_close(obj);
    break;
  case OBJECT_TYPE_PROCESS:
    if (obj->as.process.process) {
      process_release(obj->as.process.process);
    }
    break;
  case OBJECT_TYPE_THREAD:
    task_anchor_release(obj->as.thread.anchor);
    process_release(obj->as.thread.process);
    break;
  case OBJECT_TYPE_IO_PORT:
  case OBJECT_TYPE_NONE:
  case OBJECT_TYPE_MMIO:
  case OBJECT_TYPE_IRQ:
  case OBJECT_TYPE_FRAMEBUFFER:
  case OBJECT_TYPE_SYSTEM_INFO:
  case OBJECT_TYPE_PCI_BUS:
  case OBJECT_TYPE_ADJTIME:
  case OBJECT_TYPE_PROCESS_GROUP: // every member holds a reference
    // Nothing to release beyond the object itself: io_port/mmio/irq
    // state is inline, and framebuffer points at a static global that
    // outlives every object referencing it.
    break;
  default:
    klog(LOG_ERROR, "Invalid object type: %u", obj->type);
    sa_assert_check(0);
    return;
  }

  if (obj->listeners) {
    list_listener_free(obj->listeners);
    kfree(obj->listeners);
  }
  atomic_fetch_sub_u32(&live_object_count, 1);
  if (channel_end) {
    channel_release(obj);
    return;
  }
  kfree(obj);
}
