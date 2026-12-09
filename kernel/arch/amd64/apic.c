// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/apic.h>
#include <arch/amd64/gdt.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/msr.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/tlb.h>
#include <error.h>
#include <mmu.h>
#include <stddef.h>
#include <timer.h>

#include <kprintf.h>

#define IA32_APIC_BASE_MSR 0x1B
#define IA32_APIC_BASE_MSR_ENABLE 0x800

paddr_t apic_physical_base;
// The LAPIC's MMIO window, mapped once and never NULL again. Every core's
// LAPIC answers at the same physical address, so one mapping serves all of
// them - and must, since apic_register_write()/_read() reach it through
// this one global from whichever core is asking.
volatile void *apic_virtual_base;

bool apic_check(void) {
  struct cpuid_values values;
  cpuid(1, &values);
  return values.edx & CPUID_FEAT_EDX_APIC;
}

paddr_t apic_get_base(void) {
  u64 value;
  value = msr_get(IA32_APIC_BASE_MSR);

  u64 mask = 0xfffff000;
#ifdef __PHYSICAL_MEMORY_EXTENSION__
  mask |= 0x0f << 32;
#endif

  apic_physical_base = value & mask;
  return apic_physical_base;
}

// Enables this core's own LAPIC. Deliberately leaves apic_virtual_base
// alone: writing the MSR does not invalidate the mapping, and the physical
// base is identical on every core, so there is nothing to re-derive -
// while clearing it would blank a pointer all four cores read.
void apic_set_base(paddr_t apic) {
  u64 value = (apic & 0xfffff0000) | IA32_APIC_BASE_MSR_ENABLE;

#ifdef __PHYSICAL_MEMORY_EXTENSION__
  value |= (apic >> 32) & 0x0f;
#endif

  msr_set(IA32_APIC_BASE_MSR, value);
  apic_physical_base = apic;
}

static void apic_register_write(u16 reg, u32 value) {
  volatile u32 *ptr = (volatile u32 *)((volatile u8 *)apic_virtual_base + reg);
  *ptr = value;
}

static u32 apic_register_read(u16 reg) {
  volatile u32 *ptr = (volatile u32 *)((volatile u8 *)apic_virtual_base + reg);
  return *ptr;
}

static bool apic_map_base(void) {
  if (apic_virtual_base) {
    return true;
  }
  apic_virtual_base = mmu_map_frames(
      apic_physical_base, 0x400, MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT);
  return (NULL != apic_virtual_base);
}

#define APIC_REGISTER_TIMER_INITCNT 0x380

#define APIC_REGISTER_LVT_TIMER 0x320
#define APIC_REGISTER_TIMER_DIV 0x3E0
#define APIC_REGISTER_TIMER_CURRCNT 0x390

#define APIC_REGISTER_EOI 0xB0

#define APIC_LVT_TIMER_MODE_PERIODIC 0x20000
#define APIC_LVT_MASKED 0x10000

// The APIC timer's rate comes from the bus clock, which has no fixed
// relationship to the TSC frequency timer.c calibrates. Measured against
// the TSC by apic_calibrate_timer() below - a one-shot APIC timer counting
// down across a known 10ms TSC window, masked so it cannot deliver an
// interrupt mid-measurement - which the BSP calls once before smp_init().
// Every AP's apic_timer_install() reuses the result: same machine, same
// bus clock and divisor.
static u32 calibrated_ticks_per_10ms = 0;

static u32 apic_calibrate_ticks_per_10ms(void) {
  u32 tsc_khz, apic_bus_khz;
  if (timer_hypervisor_khz(&tsc_khz, &apic_bus_khz)) {
    // Divide by 16, as APIC_REGISTER_TIMER_DIV 0x3 sets.
    return apic_bus_khz * 10 / 16;
  }
  apic_register_write(APIC_REGISTER_LVT_TIMER, 32 | APIC_LVT_MASKED);
  apic_register_write(APIC_REGISTER_TIMER_DIV, 0x3);
  apic_register_write(APIC_REGISTER_TIMER_INITCNT, 0xFFFFFFFF);

  u64 start_us = timer_get_us();
  while (timer_get_us() - start_us < 2000) {
  }

  u32 remaining = apic_register_read(APIC_REGISTER_TIMER_CURRCNT);
  apic_register_write(APIC_REGISTER_TIMER_INITCNT, 0);
  u32 consumed = (0xFFFFFFFF - remaining) * 5;
  return consumed ? consumed : 0x1000; // fall back to the old guess if
                                       // the read came back nonsensical
}

// The BSP, once, before any AP exists. On demand from apic_start_timer()
// under an `if (0 == ...)` guard instead, every core takes the branch -
// they are all released from core_main()'s task_head spin at the same
// instant - and each spends 10ms hammering its own LAPIC.
void apic_calibrate_timer(void) {
  calibrated_ticks_per_10ms = apic_calibrate_ticks_per_10ms();
  kprintf("apic: calibrated timer to %u ticks/10ms\n",
          calibrated_ticks_per_10ms);
}

static u32 apic_period_count(void) {
  return calibrated_ticks_per_10ms * APIC_TIMER_TICK_MS / 10;
}

static void apic_start_timer(void) {
  apic_register_write(APIC_REGISTER_TIMER_DIV, 0x3);

  sa_assert_check(0 != calibrated_ticks_per_10ms);

  // Start timer as periodic on IRQ 0, divider 16, with the number of
  // ticks we measured above actually correspond to 10ms - scaled down
  // to APIC_TIMER_TICK_MS (see its own comment) if that's shorter.
  apic_register_write(APIC_REGISTER_LVT_TIMER,
                      32 | APIC_LVT_TIMER_MODE_PERIODIC);
  apic_register_write(APIC_REGISTER_TIMER_DIV, 0x3);
  apic_register_write(APIC_REGISTER_TIMER_INITCNT, apic_period_count());
}

// Set while this core's timer runs a shortened period for an idle deadline.
static volatile bool idle_deadline_armed[MAX_CORES];

void apic_idle_deadline_begin(u64 us) {
  u64 count = us * calibrated_ticks_per_10ms / 10000;
  if (count >= apic_period_count()) {
    return;
  }
  if (0 == count) {
    count = 1;
  }
  idle_deadline_armed[core_id_get()] = true;
  apic_register_write(APIC_REGISTER_TIMER_INITCNT, (u32)count);
}

void apic_idle_deadline_end(void) {
  u8 core = core_id_get();
  if (!idle_deadline_armed[core]) {
    return;
  }
  apic_register_write(APIC_REGISTER_TIMER_INITCNT, apic_period_count());
  idle_deadline_armed[core] = false;
}

void apic_eoi(void) {
  apic_register_write(APIC_REGISTER_EOI, 0);
}

// Temporary diagnostic: every periodic-timer interrupt this core has
// taken, regardless of is_kernel. Each core writes only its own index, so
// no lock is needed.
volatile u64 apic_timer_tick_count[MAX_CORES];

// A race-free monotonic clock for cross-core comparisons. rdtsc()-based
// timer_get_us() is per-core, so comparing one core's reading against a
// timestamp another core stamped can underflow a u64 subtraction when the
// two TSCs are out of step - not guaranteed under virtualization,
// especially coming out of a hlt. Only core 0 increments this, so there is
// no write-write race and a plain aligned 64-bit access is already atomic
// on this target. Resolution is one APIC_TIMER_TICK_MS, coarser than
// timer_get_us() but immune to that skew.
volatile u64 apic_global_tick = 0;

// See apic_take_need_resched()'s own doc comment in apic.h for why
// this exists instead of just calling task_legacy_switch() directly
// below for the is_kernel case too.
static volatile bool apic_need_resched[MAX_CORES];

// Temporary diagnostic: set and consumed counted separately, since a core
// can take several more kernel-mode ticks before its next syscall return
// checks.
volatile u64 apic_resched_deferred_count[MAX_CORES];
volatile u64 apic_resched_taken_count[MAX_CORES];

bool apic_take_need_resched(void) {
  u8 core = core_id_get();
  bool pending = apic_need_resched[core];
  apic_need_resched[core] = false;
  if (pending) {
    apic_resched_taken_count[core]++;
  }
  return pending;
}

static void int_apic_clock(struct cpu_status *r) {
  apic_eoi();
  //  kmalloc_scan();
  u8 this_core = core_id_get();
  apic_timer_tick_count[this_core]++;
  // A shortened idle period is not a tick: apic_global_tick counts
  // APIC_TIMER_TICK_MS.
  if (0 == this_core && !idle_deadline_armed[this_core]) {
    apic_global_tick++;
  }
  csprng_core_tick();
  bool is_kernel = (0x08 == r->iret_cs);
  if (is_kernel) {
    apic_need_resched[core_id_get()] = true;
    apic_resched_deferred_count[core_id_get()]++;
    return;
  }
  __asm__("cli");
  task_legacy_switch();
}

// The directed wakeup: whoever makes a task runnable pokes a core that is
// sitting idle, and that core re-enters the scheduler immediately. Without
// it a woken task waits for some core to reach task_legacy_switch() on its
// own - at worst a whole timer tick, and measurably longer under
// contention.
static void int_apic_reschedule(struct cpu_status *r) {
  apic_eoi();
  // Exactly int_apic_clock()'s split, for exactly its reason: the
  // interrupted kernel code may hold a spinlock, so switching away
  // right here could leave another core spinning on it forever.
  // Deferring sets the same flag syscall_handler() already drains.
  if (0x08 == r->iret_cs) {
    apic_need_resched[core_id_get()] = true;
    return;
  }
  __asm__("cli");
  task_legacy_switch();
}

// Destination field of the interrupt command register is the target's
// local APIC id, which is exactly what core_id_get() returns - so no
// core-index-to-apic-id mapping is needed anywhere.
void apic_send_reschedule_ipi(u8 target_apic_id) {
  apic_send_ipi(target_apic_id, APIC_VECTOR_RESCHEDULE);
}

void apic_send_ipi(u8 target_apic_id, u8 vector) {
  apic_register_write(APIC_REGISTER_ICR_HIGH, (u32)target_apic_id << 24);
  apic_register_write(APIC_REGISTER_ICR_LOW, APIC_ICR_ASSERT | vector);
}

static void int_tlb_shootdown(struct cpu_status *r) {
  (void)r;
  apic_eoi();
  tlb_quiesce();
}

// Destination shorthand 0b11 is "all excluding self", which makes the
// destination field in the high half irrelevant.

// Delivery mode 100b. The vector field is ignored for NMI delivery and
// left zero.
#define APIC_ICR_DELIVERY_NMI (4u << 8)

void apic_send_nmi_all_but_self(void) {
  if (!apic_virtual_base) {
    return;
  }
  apic_register_write(APIC_REGISTER_ICR_LOW, APIC_ICR_ALL_BUT_SELF |
                                                 APIC_ICR_DELIVERY_NMI |
                                                 APIC_ICR_ASSERT);
}

void apic_broadcast_reschedule_ipi(void) {
  apic_register_write(APIC_REGISTER_ICR_LOW, APIC_ICR_ALL_BUT_SELF |
                                                 APIC_ICR_ASSERT |
                                                 APIC_VECTOR_RESCHEDULE);
}

void apic_timer_install(void) {
  set_handler(0x20, (interrupt_handler)int_apic_clock);
  set_handler(APIC_VECTOR_RESCHEDULE, (interrupt_handler)int_apic_reschedule);
  set_handler(APIC_VECTOR_TLB_SHOOTDOWN, (interrupt_handler)int_tlb_shootdown);
  apic_start_timer();
}

bool apic_enable(void) {
  if (!apic_check()) {
    return false;
  }
  apic_set_base(apic_get_base());

  if (!apic_map_base()) {
    return false;
  }

  apic_register_write(0xF0, apic_register_read(0xF0) | (1 << 8));
  return true;
}
