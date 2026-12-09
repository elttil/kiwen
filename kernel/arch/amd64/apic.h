// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <typedefs.h>

// The periodic tick is what makes task_legacy_switch() run at all for a
// task sitting in a tight kpoll()-timeout loop, so this bounds how long a
// changed wait condition can go unnoticed. Scales the 10ms-calibrated
// count, so changing it needs no new calibration math. Exposed because
// task.c's scoring scan converts apic_global_tick units back into the
// microsecond scale WAKE_HINT_WEIGHT_US is expressed in.
#define APIC_TIMER_TICK_MS 10

// Temporary diagnostic, see apic.c's own comment on the definition.
#define APIC_TIMER_TICK_COUNT_MAX_CORES 64
extern volatile u64 apic_timer_tick_count[APIC_TIMER_TICK_COUNT_MAX_CORES];

// Race-free, single-writer (core 0 only) monotonic tick count - see
// apic.c's own doc comment on the definition for why this exists
// instead of rdtsc()-based timer_get_us() for cross-core comparisons.
extern volatile u64 apic_global_tick;

// Set by int_apic_clock() when a timer tick lands while this core was in
// kernel mode: task_legacy_switch() cannot safely run there, since the
// interrupted code may hold a spinlock. Returns whether a tick was
// deferred and clears it - syscall_handler() calls this once the syscall
// body has finished, so no lock from this syscall is held, and runs the
// switch then rather than dropping the tick. Without it a syscall-heavy
// task dodges every tick and starves the core.
bool apic_take_need_resched(void);

// Vector for the directed wakeup below. High and otherwise unused;
// every vector has an isr stub (idt.c's isr_list), so nothing else is
// needed to claim one.
#define APIC_VECTOR_RESCHEDULE 0xFD
// Flushes the TLB and nothing else; see tlb_shootdown().
#define APIC_VECTOR_TLB_SHOOTDOWN 0xFC

// Interrupt command register, and its "assert" level bit - required
// for every delivery mode except INIT level-deassert.
#define APIC_REGISTER_ICR_LOW 0x300
#define APIC_REGISTER_ICR_HIGH 0x310
#define APIC_ICR_ASSERT (1 << 14)
// Destination shorthand: every core except the one writing this.
#define APIC_ICR_ALL_BUT_SELF (3u << 18)

// Makes `target_apic_id` re-enter the scheduler now. Poke an idle core
// rather than broadcasting: the handler runs a full O(n) scheduler scan
// under the global task lock.
void apic_send_reschedule_ipi(u8 target_apic_id);
void apic_send_ipi(u8 target_apic_id, u8 vector);

// Same vector, delivered to every core but this one in a single
// register write (the interrupt command register's own
// all-excluding-self destination shorthand), for when there is no
// single obvious core to aim at. Callers must rate-limit this - see
// task_poke_idle_core().
void apic_broadcast_reschedule_ipi(void);

// Stops every other core dead, for panic() (kernel/panic.h) and
// nothing else.
//
// NMI delivery, not an ordinary vector: a fixed-vector IPI is only
// taken when the target has interrupts enabled, and this kernel runs
// a great deal of code with them off - every isr stub opens with cli,
// so does syscall entry, is_halted() brackets its own check in cli/sti,
// and task_exit() requires them already masked. A plain IPI would
// therefore fail to stop exactly the cores most likely to be
// mid-critical-section. NMI ignores the interrupt flag.
//
// Does not wait for delivery (nothing here reads the ICR's own
// delivery-status bit), so this cannot hang - which is the property
// that matters when the kernel has already declared itself broken.
// See nmi_fault() in arch/amd64/idt.c for the other end.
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

// Acks the local APIC's in-service interrupt. Needed any time a vector is
// dispatched, the no-handler case included: without it the LAPIC never
// considers the interrupt serviced, and a level-triggered PCI device - one
// leaving its IRQ line asserted until a driver acks it - re-arrives
// forever.
void apic_eoi(void);
