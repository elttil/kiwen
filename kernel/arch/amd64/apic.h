// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <typedefs.h>

// The scheduler tick, and the unit apic_global_tick counts in.
#define APIC_TIMER_TICK_MS 10

// Written by core 0 only; unlike rdtsc(), comparable across cores.
extern volatile u64 apic_global_tick;

// Shared by every core: each LAPIC answers at the same physical address.
extern volatile void *apic_virtual_base;

// Whether a tick or reschedule IPI landed in kernel mode since the last call,
// where switching is unsafe because the interrupted code may hold a spinlock.
bool apic_take_need_resched(void);

#define APIC_VECTOR_RESCHEDULE 0xFD
// Flushes the TLB and nothing else; see tlb_shootdown().
#define APIC_VECTOR_TLB_SHOOTDOWN 0xFC

#define APIC_REGISTER_ESR 0x280
// Interrupt command register, and its "assert" level bit - required
// for every delivery mode except INIT level-deassert.
#define APIC_REGISTER_ICR_LOW 0x300
#define APIC_REGISTER_ICR_HIGH 0x310
#define APIC_ICR_ASSERT (1 << 14)
// Destination shorthand: every core except the one writing this.
#define APIC_ICR_ALL_BUT_SELF (3u << 18)

// Poke an idle core rather than broadcasting: the handler runs a full O(n)
// scheduler scan under the global task lock.
void apic_send_reschedule_ipi(u8 target_apic_id);
void apic_send_ipi(u8 target_apic_id, u8 vector);

// Callers must rate-limit this.
void apic_broadcast_reschedule_ipi(void);

// For panic() only. NMI, since a fixed vector waits while a core has
// interrupts masked; and it never waits for delivery, so it cannot hang.
void apic_send_nmi_all_but_self(void);

bool apic_enable(void);
bool apic_check(void);
paddr_t apic_get_base(void);
void apic_set_base(paddr_t apic);
void apic_timer_install(void);
// Measures the APIC timer against the TSC. The BSP calls this once,
// before smp_init(); apic_timer_install() asserts it has happened.
void apic_calibrate_timer(void);
// For a core about to hlt: the next timer interrupt comes `us` from now
// instead of at the next tick, if that is sooner. _end() restores the tick.
void apic_idle_deadline_begin(u64 us);
void apic_idle_deadline_end(void);

// Needed for every dispatched vector, including one with no handler.
void apic_eoi(void);
