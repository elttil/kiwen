// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef IRQ_H
#define IRQ_H
#include <object.h>
#include <typedefs.h>

// IOAPIC interrupt lines, one per GSI, and MSI vectors as objects.
// Readiness is the object's can_read, so kpoll() on it is the wait. Every subscriber on a line is
// woken on each interrupt; telling whose device raised it is the driver's
// job.
WARN_UNUSED err_t irq_subscribe(u8 ioapic_id, u8 pin, bool active_low,
                                bool level, struct object *alloc,
                                struct object **out);
WARN_UNUSED err_t irq_subscribe_isa(u8 isa_irq, struct object *alloc,
                                    struct object **out);
// A vector for message-signalled interrupts, owned until irq_msi_free().
WARN_UNUSED err_t irq_msi_allocate(u8 *out_vector);
// Every object subscribed to the vector must already be closed.
void irq_msi_free(u8 vector);
// What a device writes to raise `vector`.
void irq_msi_message(u8 vector, u64 *out_address, u32 *out_data);
WARN_UNUSED err_t irq_msi_subscribe(u8 vector, struct object *alloc,
                                    struct object **out);
WARN_UNUSED err_t irq_ack(struct object *obj);
// From object_release(), before the object is torn down: the handler must not
// reach it after that.
void irq_close(struct object *obj);

#endif // IRQ_H
