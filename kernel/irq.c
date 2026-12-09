// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/apic.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/ioapic.h>
#include <error.h>
#include <irq.h>
#include <object.h>
#include <task.h>

#define IRQ_LINES 64
#define IRQ_CASCADE 2
#define IRQ_VECTOR_BASE 0x20
// Vectors from 0xF0 up are the kernel's IPIs and the spurious vector.
#define IRQ_MSI_FIRST (IRQ_VECTOR_BASE + IRQ_LINES)
#define IRQ_MSI_END 0xF0
#define IRQ_VECTORS (IRQ_MSI_END - IRQ_VECTOR_BASE)

#define MSI_ADDRESS_BASE 0xFEE00000ull

struct irq_vector {
  struct list_object_ctx listeners;
  bool has_interrupt;
  bool enabled;
  bool is_msi;
  u8 ioapic_id;
  u8 pin;
};

static struct irq_vector irq_vectors[IRQ_VECTORS];
static lock_t irq_vectors_lock;

static struct irq_vector *vector_of(u8 vector) {
  if (vector < IRQ_VECTOR_BASE || vector >= IRQ_MSI_END) {
    return NULL;
  }
  return &irq_vectors[vector - IRQ_VECTOR_BASE];
}

static void notify_listeners(struct irq_vector *v) {
  for (u32 i = 0; i < v->listeners.length; i++) {
    struct object *obj;
    sa_assert_check(list_object_get(&v->listeners, i, &obj));
    if (obj) {
      object_notify_can_read(obj, true);
    }
  }
}

static void irq_handler(struct cpu_status *r) {
  struct irq_vector *v = vector_of((u8)r->vector_number);
  sa_assert_check(v);
  lock_acquire(&irq_vectors_lock);
  // A device can still raise a freed MSI vector.
  if (!v->enabled) {
    apic_eoi();
    lock_release(&irq_vectors_lock);
    return;
  }
  // A message is an edge: nothing re-raises it, so there is no line to mask.
  if (!v->is_msi) {
    ioapic_set_mask_irq(v->ioapic_id, v->pin, true);
  }
  apic_eoi();
  v->has_interrupt = true;
  notify_listeners(v);
  lock_release(&irq_vectors_lock);
}

// Only an ack ends a pending interrupt, so a subscriber that is not told
// about one may wait on it forever.
WARN_UNUSED static err_t add_listener(struct irq_vector *v,
                                      struct object *obj) {
  if (!list_object_add(&v->listeners, &kernel_allocator, obj, NULL)) {
    return ERROR_NO_MEMORY;
  }
  if (v->has_interrupt) {
    object_notify_can_read(obj, true);
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED static err_t irq_enable_line(u8 vector, u8 ioapic_id, u8 pin,
                                         bool active_low, bool level,
                                         struct object *obj) {
  struct irq_vector *v = vector_of(vector);
  lock_acquire(&irq_vectors_lock);
  if (v->enabled) {
    err_t err = add_listener(v, obj);
    lock_release(&irq_vectors_lock);
    return err;
  }

  v->enabled = true;
  v->is_msi = false;
  v->has_interrupt = false;
  v->ioapic_id = ioapic_id;
  v->pin = pin;
  list_object_init(&v->listeners);
  if (!list_object_add(&v->listeners, &kernel_allocator, obj, NULL)) {
    // enabled back to false, or this line is left claimed with no
    // listener and no handler installed: the next subscriber would take
    // the branch above and never reach handler_install() either.
    list_object_free(&v->listeners);
    v->enabled = false;
    lock_release(&irq_vectors_lock);
    return ERROR_NO_MEMORY;
  }
  lock_release(&irq_vectors_lock);
  ioapic_handler_install(ioapic_id, pin, vector, active_low, level,
                         irq_handler, 0);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t irq_subscribe(u8 ioapic_id, u8 pin, bool active_low,
                                bool level, struct object *alloc,
                                struct object **out) {
  u32 gsi;
  if (!ioapic_gsi(ioapic_id, pin, &gsi)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (gsi >= IRQ_LINES || IRQ_CASCADE == gsi) {
    return ERROR_INVALID_ARGUMENT;
  }
  u8 vector = (u8)(IRQ_VECTOR_BASE + gsi);
  // A line the kernel already handles itself (the PIT, the spurious IRQ15)
  // would lose its handler to handler_install().
  interrupt_handler existing = handler_get(vector);
  if (existing && irq_handler != existing) {
    return ERROR_PERMISSION_DENIED;
  }

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_IRQ);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  obj->as.irq.vector = vector;

  err_t err = irq_enable_line(vector, ioapic_id, pin, active_low, level, obj);
  if (ERROR_SUCCESS != err) {
    object_release(obj);
    return err;
  }
  *out = obj;
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t irq_subscribe_isa(u8 isa_irq, struct object *alloc,
                                    struct object **out) {
  u8 ioapic_id, pin;
  bool active_low, level;
  if (!ioapic_from_isa_irq(isa_irq, &ioapic_id, &pin, &active_low, &level)) {
    return ERROR_INVALID_ARGUMENT;
  }
  return irq_subscribe(ioapic_id, pin, active_low, level, alloc, out);
}

WARN_UNUSED err_t irq_msi_allocate(u8 *out_vector) {
  lock_acquire(&irq_vectors_lock);
  for (u32 vector = IRQ_MSI_FIRST; vector < IRQ_MSI_END; vector++) {
    struct irq_vector *v = vector_of((u8)vector);
    interrupt_handler existing = handler_get((u8)vector);
    if (v->enabled || (existing && irq_handler != existing)) {
      continue;
    }
    v->enabled = true;
    v->is_msi = true;
    v->has_interrupt = false;
    list_object_init(&v->listeners);
    handler_install((u8)vector, irq_handler, 0);
    lock_release(&irq_vectors_lock);
    *out_vector = (u8)vector;
    return ERROR_SUCCESS;
  }
  lock_release(&irq_vectors_lock);
  return ERROR_EXHAUSTED;
}

void irq_msi_free(u8 vector) {
  struct irq_vector *v = vector_of(vector);
  lock_acquire(&irq_vectors_lock);
  sa_assert_check(v && v->enabled && v->is_msi &&
                  0 == list_object_num_entries(&v->listeners));
  list_object_free(&v->listeners);
  v->has_interrupt = false;
  v->enabled = false;
  lock_release(&irq_vectors_lock);
}

void irq_msi_message(u8 vector, u64 *out_address, u32 *out_data) {
  // Physical destination APIC 0, the core the IOAPIC routes every line to;
  // fixed delivery, edge.
  *out_address = MSI_ADDRESS_BASE;
  *out_data = vector;
}

WARN_UNUSED err_t irq_msi_subscribe(u8 vector, struct object *alloc,
                                    struct object **out) {
  struct object *obj = object_allocate(alloc, OBJECT_TYPE_IRQ);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  obj->as.irq.vector = vector;
  struct irq_vector *v = vector_of(vector);
  lock_acquire(&irq_vectors_lock);
  sa_assert_check(v && v->enabled && v->is_msi);
  err_t err = add_listener(v, obj);
  lock_release(&irq_vectors_lock);
  if (ERROR_SUCCESS != err) {
    object_release(obj);
    return err;
  }
  *out = obj;
  return ERROR_SUCCESS;
}

// Clears the pending flag, unmasks a line, and drops obj->ready.can_read
// so kpoll() blocks again until the next real interrupt.
//
// This object's ready.can_read is cleared whether or not this call is the
// one that finds has_interrupt still true. irq_handler() sets every
// listener's ready.can_read, so clearing only on the ack that wins the EOI
// race leaves the loser permanently ready. Per-object "do I have an
// unacknowledged wake" and per-line "has anyone EOI'd the hardware" are
// different questions.
WARN_UNUSED err_t irq_ack(struct object *obj) {
  if (OBJECT_TYPE_IRQ != obj->type) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct irq_vector *v = vector_of(obj->as.irq.vector);
  sa_assert_check(v);
  lock_acquire(&irq_vectors_lock);
  sa_assert_check(v->enabled);
  // Snapshot and clear before touching has_interrupt/EOI below, and still
  // under the lock: irq_handler() could otherwise set it back to true for
  // a genuinely new interrupt in the gap.
  bool was_pending = obj->ready.can_read;
  obj->ready.can_read = false;
  if (!v->has_interrupt) {
    lock_release(&irq_vectors_lock);
    return was_pending ? ERROR_SUCCESS : ERROR_READ_WOULD_BLOCK;
  }
  v->has_interrupt = false;
  if (!v->is_msi) {
    ioapic_set_mask_irq(v->ioapic_id, v->pin, false);
  }
  lock_release(&irq_vectors_lock);
  return ERROR_SUCCESS;
}

void irq_close(struct object *obj) {
  struct irq_vector *v = vector_of(obj->as.irq.vector);
  sa_assert_check(v);
  lock_acquire(&irq_vectors_lock);
  for (u32 i = 0; i < v->listeners.length; i++) {
    struct object *o;
    sa_assert_check(list_object_get(&v->listeners, i, &o));
    if (o == obj) {
      list_object_remove(&v->listeners, i);
      break;
    }
  }
  // Nobody is left to ack it, and the line stays in service until someone
  // does.
  if (0 == list_object_num_entries(&v->listeners) && v->has_interrupt) {
    v->has_interrupt = false;
    if (!v->is_msi) {
      ioapic_set_mask_irq(v->ioapic_id, v->pin, false);
    }
  }
  lock_release(&irq_vectors_lock);
}
