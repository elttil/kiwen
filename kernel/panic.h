// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef PANIC_H
#define PANIC_H
#include <stdbool.h>
#include <typedefs.h>

// The kernel is broken and cannot continue. Stops every other core
// dead, prints why, and halts this one forever - the machine stays up
// so an operator can read it, and only a power cycle ends it.
//
// Never returns, and never for a userland fault: a process dying is an
// ordinary event with its own path (see fault_finish() in
// arch/amd64/idt.c).
__attribute__((noreturn, format(printf, 1, 2))) void panic(const char *fmt,
                                                           ...);

// Whether a panic has already been claimed, by this core or another
// one. For the fault handlers, which must not start a second
// diagnostic dump on top of one in progress, and for nmi_fault(),
// which halts only when the NMI it is handling came from panic()'s own
// core-stop rather than from something else entirely.
bool panic_in_progress(void);

// Called by nmi_fault() once a stopped core is about to halt, purely
// so the panic report can say how many answered.
void panic_acknowledge_stop(void);

// Claims the panic and stops every other core, without printing a
// report yet - for a fault handler that wants the machine quiet before
// it prints its own diagnostics. Idempotent for the owning core; halts
// any other core that reaches it. panic() calls this itself, so a
// handler that calls both gets one stop and one report.
void panic_begin(void);

// Halts the calling core forever: interrupts off, hlt in a loop.
// Separate from panic() for the cores that are being stopped rather
// than doing the stopping, and for a second core that faults while a
// panic is already running.
__attribute__((noreturn)) void panic_halt_forever(void);
#endif // PANIC_H
