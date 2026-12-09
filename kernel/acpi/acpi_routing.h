// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef ACPI_ROUTING_H
#define ACPI_ROUTING_H
#include <stdbool.h>
#include <typedefs.h>

struct multiboot_tag;
struct object;

struct acpi_irq_route {
  u32 gsi;
  bool active_low;
  bool level;
};

// Runs the firmware's AML once to collect every _PRT entry. False if there is
// no ACPI or no routing in it. Call after pci_scan(), before any IRQ is opened.
bool acpi_routing_init(struct multiboot_tag *tags, struct object *alloc);

// `interrupt_pin` is PCI config offset 0x3D as read: 1 is INTA.
bool acpi_pci_irq(u8 bus, u8 device, u8 interrupt_pin,
                  struct acpi_irq_route *out);

#endif // ACPI_ROUTING_H
