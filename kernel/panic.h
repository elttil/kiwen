// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef PANIC_H
#define PANIC_H
#include <stdbool.h>
#include <typedefs.h>

// Stops every core and halts. Never for a userland fault.
__attribute__((noreturn, format(printf, 1, 2))) void panic(const char *fmt,
                                                           ...);

bool panic_in_progress(void);

// For nmi_fault(), once a stopped core is about to halt.
void panic_acknowledge_stop(void);

// Claims the panic and stops every other core without a report. Idempotent
// for the owning core; halts any other core that reaches it.
void panic_begin(void);

// Interrupts off, hlt in a loop.
__attribute__((noreturn)) void panic_halt_forever(void);
#endif // PANIC_H
