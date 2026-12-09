// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef ACPI_HOST_H
#define ACPI_HOST_H
#include <uacpi/types.h>

struct object;

// Before any uacpi_* call: every uACPI allocation is charged to `alloc`.
void acpi_host_init(struct object *alloc, uacpi_phys_addr rsdp);

#endif // ACPI_HOST_H
