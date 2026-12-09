// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef MPTABLE_H
#define MPTABLE_H
#include <stdbool.h>
#include <typedefs.h>

struct mp_irq {
  u8 ioapic_id;
  u8 ioapic_pin;
  bool active_low;
  bool level;
};

// False if the firmware provides no MP table.
bool mptable_init(void);

// `interrupt_pin` is PCI config offset 0x3D as read: 1 is INTA.
bool mptable_pci_irq(u8 bus, u8 device, u8 interrupt_pin, struct mp_irq *out);

#endif // MPTABLE_H
