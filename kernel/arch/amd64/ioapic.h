// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/idt.h>
#include <multiboot2.h>
#include <stdbool.h>

struct object;

void ioapic_init(struct multiboot_tag *tags, struct object *alloc);
bool ioapic_gsi(u8 id, u8 num, u32 *gsi);
bool ioapic_from_gsi(u32 gsi, u8 *id, u8 *num);
bool ioapic_from_isa_irq(u8 irq, u8 *id, u8 *num, bool *active_low,
                         bool *level);
void ioapic_handler_install(u8 id, u8 num, u8 vector, bool active_low,
                            bool level, interrupt_handler handler, u8 dpl);
void ioapic_set_mask_irq(u8 id, u8 num, bool mask);
