// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <arch/amd64/smp.h>
#include <atomic.h>
#include <channel.h>
#include <dma.h>
#include <drivers/framebuffer.h>
#include <drivers/serial.h>
#include <error.h>
#include <irq.h>
#include <kmalloc.h>
#include <mmio.h>
#include <object.h>
#include <panic.h>
#include <pci.h>
#include <shm.h>
#include <string.h>
#include <syscalls.h>
#include <task.h>
#include <timer.h>

struct object_core_counter {
  i64 delta;
  u8 pad[56];
} __attribute__((aligned(64)));
static struct object_core_counter live_object_delta[MAX_CORES];

// Static because kmalloc draws on it before anything could allocate it.
struct object kernel_allocator = {
    .type = OBJECT_TYPE_ALLOCATOR,
    .as.allocator =
        {
            .tier = ALLOC_TIER_BEST_EFFORT,
            .limit = ALLOC_NO_LIMIT,
        },
    .references = 1,
};

u64 object_live_count(void) {
  i64 total = 0;
  for (u32 c = 0; c < MAX_CORES; c++) {
    total += __atomic_load_n(&live_object_delta[c].delta, __ATOMIC_RELAXED);
  }
  return total > 0 ? (u64)total : 0;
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
  case OBJECT_TYPE_DMA_MAP:
    return OBJECT_SIZE(dma_map);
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
  case OBJECT_TYPE_SERIAL:
    return offsetof(struct object, as);
  default:
    panic("object_size: invalid object type %u", type);
  }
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
  lock_init(&obj->listeners_lock);
  u8 core = smp_cores_alive() ? core_id_get() : 0;
  __atomic_fetch_add(&live_object_delta[core].delta, 1, __ATOMIC_RELAXED);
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

static void object_notify_one(struct object *obj, struct listener *listener,
                              bool *wake_any, u64 *wake_cores) {
  // Closed wakes every listener, which finds out through its next recv or
  // send.
  bool closed = obj->ready.is_closed;
  bool update_read =
      closed || ((KEVENT_CAN_READ & listener->flags) && obj->ready.can_read);
  bool update_write =
      closed || ((KEVENT_CAN_WRITE & listener->flags) && obj->ready.can_write);

  if (!(update_read || update_write)) {
    return;
  }

  lock_acquire(&listener->lock);
  // Under listener->lock: kpoll_final() reads ready and clears this flag
  // under the same lock, so an unlocked check can skip a listener it is
  // about to drop from updates.
  if (listener->has_sent_update) {
    lock_release(&listener->lock);
    return;
  }

  // NULL once its kpoll let go of it; this object's side frees it later.
  // Set, the kpoll cannot be freed while listener->lock is held.
  struct kpoll *poll = listener->poll;
  if (!poll) {
    lock_release(&listener->lock);
    return;
  }

  lock_acquire(&poll->updates_lock);

  // Cannot fail: kpoll() reserved this list at registration.
  bool queued = list_listener_add(&poll->updates, NULL, listener,
                                  &listener->update_index);
  sa_assert_check(queued);
  sa_assert_check(0 != list_listener_num_entries(&poll->updates));

  lock_release(&poll->updates_lock);

  listener->has_sent_update = true;

  struct task_anchor *owner = listener->owner;
  lock_acquire(&owner->lock);
  if (owner->task) {
    int target = task_wake_target(owner->task);
    if (TASK_WAKE_ANY == target) {
      task_add_wake_hint(owner->task);
      *wake_any = true;
    } else if (0 <= target) {
      *wake_cores |= 1ull << target;
    }
  }
  lock_release(&owner->lock);

  lock_release(&listener->lock);
}

void object_notify_listeners(struct object *obj) {
  bool wake_any = false;
  u64 wake_cores = 0;
  lock_acquire(&obj->listeners_lock);
  if (obj->inline_listener) {
    object_notify_one(obj, obj->inline_listener, &wake_any, &wake_cores);
  }
  struct list_listener_ctx *listeners = obj->listeners;
  if (listeners) {
    for (u32 i = 0;; i++) {
      struct listener *listener;
      if (!list_listener_get(listeners, i, &listener)) {
        break;
      }
      if (!listener) {
        continue;
      }
      object_notify_one(obj, listener, &wake_any, &wake_cores);
    }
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

WARN_UNUSED err_t object_add_listener(struct object *obj,
                                      struct listener *listener,
                                      struct object *alloc) {
  lock_acquire(&obj->listeners_lock);
  if (!obj->listeners) {
    if (obj->inline_listener) {
      struct listener *existing = obj->inline_listener;
      lock_acquire(&existing->lock);
      bool on_poll = NULL != existing->poll;
      lock_release(&existing->lock);
      if (!on_poll) {
        obj->inline_listener = NULL;
        listener_unlink_obj(existing);
      }
    }
    if (!obj->inline_listener) {
      obj->inline_listener = listener;
      lock_release(&obj->listeners_lock);
      return ERROR_SUCCESS;
    }
    obj->listeners = kmalloc_from(alloc, sizeof(*obj->listeners));
    if (!obj->listeners) {
      lock_release(&obj->listeners_lock);
      return ERROR_NO_MEMORY;
    }
    list_listener_init(obj->listeners);
    if (!list_listener_add(obj->listeners, alloc, obj->inline_listener, NULL)) {
      list_listener_free(obj->listeners);
      kfree(obj->listeners);
      obj->listeners = NULL;
      lock_release(&obj->listeners_lock);
      return ERROR_NO_MEMORY;
    }
    obj->inline_listener = NULL;
  }
  // Frees the listeners their kpoll let go of, so they cannot pile up.
  for (u32 i = 0;; i++) {
    struct listener *dropped;
    if (!list_listener_get(obj->listeners, i, &dropped)) {
      break;
    }
    if (!dropped) {
      continue;
    }
    lock_acquire(&dropped->lock);
    bool on_poll = NULL != dropped->poll;
    lock_release(&dropped->lock);
    if (on_poll) {
      continue;
    }
    list_listener_remove(obj->listeners, i);
    listener_unlink_obj(dropped);
  }
  if (!list_listener_add(obj->listeners, alloc, listener, NULL)) {
    lock_release(&obj->listeners_lock);
    return ERROR_NO_MEMORY;
  }
  lock_release(&obj->listeners_lock);
  return ERROR_SUCCESS;
}

// obj->ready is written under listeners_lock, released before
// object_notify_listeners() takes it again. A rise also wakes a wait.obj
// waiter, which has no listener.
void object_notify_can_read(struct object *obj, bool can_read) {
  lock_acquire(&obj->listeners_lock);
  bool rose = can_read && !obj->ready.can_read;
  obj->ready.can_read = can_read;
  int target = rose ? waiter_wake_target(obj) : TASK_WAKE_NONE;
  lock_release(&obj->listeners_lock);
  if (!can_read) {
    return;
  }
  object_notify_listeners(obj);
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
  object_notify_listeners(obj);
  task_wake(target);
}

void object_notify_is_closed(struct object *obj) {
  lock_acquire(&obj->listeners_lock);
  bool rose = !obj->ready.is_closed;
  obj->ready.is_closed = true;
  int target = rose ? waiter_wake_target(obj) : TASK_WAKE_NONE;
  lock_release(&obj->listeners_lock);
  object_notify_listeners(obj);
  task_wake(target);
}

// TIMEOUT_IPC_DEFAULT asks the object; anything else is taken as given.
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
  if (OBJECT_TYPE_SERIAL == obj->type) {
    return serial_ipc_send(buffer, objects, object_count, rc);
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

// A successful mmap takes a reference on `obj`, released by the munmap.
// `out_mapped` is how much really went in, which is not always `length`: a
// DMA object is an all-or-nothing region whose size the caller may not
// know. task_mmap() records that, not the request. The page tables the
// mapping needs are charged to `payer`.
WARN_UNUSED err_t object_mmap(struct object *obj, void *addr, size_t length,
                              int prot, int flags, size_t offset,
                              size_t *out_mapped, void **out,
                              struct object *payer) {
  err_t err;
  switch (obj->type) {
  case OBJECT_TYPE_DMA:
    err = dma_mmap(obj, addr, length, prot, flags, offset, out_mapped, out,
                   payer);
    break;
  case OBJECT_TYPE_MMIO:
    err = mmio_mmap(obj, addr, length, prot, flags, offset, out_mapped, out,
                    payer);
    break;
  case OBJECT_TYPE_FRAMEBUFFER:
    err = framebuffer_mmap(obj, addr, length, prot, flags, offset, out_mapped,
                           out, payer);
    break;
  case OBJECT_TYPE_SHM:
    err = shm_mmap(obj, addr, length, prot, flags, offset, out_mapped, out,
                   payer);
    break;
  case OBJECT_TYPE_NONE:
  case OBJECT_TYPE_CHANNEL_READER:
  case OBJECT_TYPE_CHANNEL_WRITER:
  case OBJECT_TYPE_KPOLL:
  case OBJECT_TYPE_IO_PORT:
  case OBJECT_TYPE_DMA_MAP:
  case OBJECT_TYPE_IRQ:
  case OBJECT_TYPE_PROCESS:
  case OBJECT_TYPE_THREAD:
  case OBJECT_TYPE_PROCESS_GROUP:
  case OBJECT_TYPE_ALLOCATOR:
  case OBJECT_TYPE_SYSTEM_INFO:
  case OBJECT_TYPE_PCI_BUS:
  case OBJECT_TYPE_PCI_FUNCTION:
  case OBJECT_TYPE_ADJTIME:
  case OBJECT_TYPE_SERIAL:
    return ERROR_OD_HAS_NO_MMAP;
  default:
    panic("object_mmap: invalid object type %u", obj->type);
  }
  if (ERROR_SUCCESS == err) {
    atomic_fetch_add_u32(&obj->references, 1);
  }
  return err;
}

// Lets go of every listener still on obj, before obj is freed.
static void object_invalidate_listeners(struct object *obj) {
  lock_acquire(&obj->listeners_lock);
  if (obj->inline_listener) {
    struct listener *listener = obj->inline_listener;
    obj->inline_listener = NULL;
    listener_unlink_obj(listener);
  }
  for (u32 i = 0; obj->listeners; i++) {
    struct listener *listener;
    if (!list_listener_get(obj->listeners, i, &listener)) {
      break;
    }
    if (!listener) {
      continue;
    }
    list_listener_remove(obj->listeners, i);
    listener_unlink_obj(listener);
  }
  lock_release(&obj->listeners_lock);
}

// False once references reached 0. Under listeners_lock, which
// object_release() also decrements under.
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
  case OBJECT_TYPE_DMA:     // dma_close() orders its own
  case OBJECT_TYPE_DMA_MAP: // as does dma_map_close()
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
  case OBJECT_TYPE_SERIAL:
    return NULL;
  default:
    panic("derived_device: invalid object type %u", obj->type);
  }
}

void object_release(struct object *obj) {
  lock_acquire(&obj->listeners_lock);
  sa_assert_check(0 != atomic_load_u32(&obj->references));
  u32 prior = atomic_fetch_sub_u32(&obj->references, 1);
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
  case OBJECT_TYPE_DMA_MAP:
    dma_map_close(obj);
    break;
  case OBJECT_TYPE_SHM:
    shm_close(obj);
    break;
  case OBJECT_TYPE_KPOLL:
    // Each listener's ->poll points into this object.
    lock_acquire(&obj->as.kpoll.lock);
    for (u32 i = 0; i < obj->as.kpoll.list.length; i++) {
      struct listener *listener;
      sa_assert_check(list_listener_get(&obj->as.kpoll.list, i, &listener));
      if (!listener) {
        continue;
      }
      kpoll_unlink_listener(&obj->as.kpoll, i, listener);
    }
    lock_release(&obj->as.kpoll.lock);
    list_listener_free(&obj->as.kpoll.list);
    list_listener_free(&obj->as.kpoll.updates);
    alloc_release(obj->as.kpoll.payer);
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
  case OBJECT_TYPE_SERIAL:
  case OBJECT_TYPE_PROCESS_GROUP: // every member holds a reference
  case OBJECT_TYPE_ALLOCATOR:     // alloc_closed(), below
    break;
  default:
    panic("object_release: invalid object type %u", obj->type);
  }

  if (obj->listeners) {
    list_listener_free(obj->listeners);
    kfree(obj->listeners);
  }
  u8 core = smp_cores_alive() ? core_id_get() : 0;
  __atomic_fetch_sub(&live_object_delta[core].delta, 1, __ATOMIC_RELAXED);
  if (channel_end) {
    channel_release(obj);
    return;
  }
  // Freed by alloc_reap() once nothing is charged to it.
  if (OBJECT_TYPE_ALLOCATOR == obj->type) {
    alloc_closed(obj);
    return;
  }
  kfree(obj);
}
