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
#include <panic.h>
#include <stddef.h>
#include <timer.h>

#include <kprintf.h>

#define IA32_APIC_BASE_MSR 0x1B
#define IA32_APIC_BASE_MSR_ENABLE 0x800
#define IA32_APIC_BASE_MSR_ADDRESS 0xfffff000

#define APIC_VECTOR_TIMER 0x20

paddr_t apic_physical_base;
volatile void *apic_virtual_base;

bool apic_check(void) {
  struct cpuid_values values;
  cpuid(1, &values);
  return values.edx & CPUID_FEAT_EDX_APIC;
}

paddr_t apic_get_base(void) {
  u64 value;
  value = msr_get(IA32_APIC_BASE_MSR);

  apic_physical_base = value & IA32_APIC_BASE_MSR_ADDRESS;
  return apic_physical_base;
}

void apic_set_base(paddr_t apic) {
  u64 value = (apic & IA32_APIC_BASE_MSR_ADDRESS) | IA32_APIC_BASE_MSR_ENABLE;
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

// Measured once by the BSP; every AP has the same bus clock and divisor.
static u32 calibrated_ticks_per_10ms = 0;

static u32 apic_calibrate_ticks_per_10ms(void) {
  u32 tsc_khz, apic_bus_khz;
  if (timer_hypervisor_khz(&tsc_khz, &apic_bus_khz)) {
    // Divide by 16, as APIC_REGISTER_TIMER_DIV 0x3 sets.
    return apic_bus_khz * 10 / 16;
  }
  apic_register_write(APIC_REGISTER_LVT_TIMER, APIC_VECTOR_TIMER | APIC_LVT_MASKED);
  apic_register_write(APIC_REGISTER_TIMER_DIV, 0x3);
  apic_register_write(APIC_REGISTER_TIMER_INITCNT, 0xFFFFFFFF);

  u64 start_us = timer_get_us();
  while (timer_get_us() - start_us < 2000) {
  }

  u32 remaining = apic_register_read(APIC_REGISTER_TIMER_CURRCNT);
  apic_register_write(APIC_REGISTER_TIMER_INITCNT, 0);
  u32 consumed = (0xFFFFFFFF - remaining) * 5;
  if (0 == consumed) {
    panic("apic: timer did not count during calibration (current count %x)",
          remaining);
  }
  return consumed;
}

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

  apic_register_write(APIC_REGISTER_LVT_TIMER,
                      APIC_VECTOR_TIMER | APIC_LVT_TIMER_MODE_PERIODIC);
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

// Only core 0 writes it, so a plain aligned 64-bit access is atomic enough.
volatile u64 apic_global_tick = 0;

static volatile bool apic_need_resched[MAX_CORES];

bool apic_take_need_resched(void) {
  u8 core = core_id_get();
  bool pending = apic_need_resched[core];
  apic_need_resched[core] = false;
  return pending;
}

static void int_apic_clock(struct cpu_status *r) {
  apic_eoi();
  u8 this_core = core_id_get();
  // A shortened idle period is not a tick: apic_global_tick counts
  // APIC_TIMER_TICK_MS.
  if (0 == this_core && !idle_deadline_armed[this_core]) {
    apic_global_tick++;
  }
  csprng_core_tick();
  bool is_kernel = (GDT_KERNEL_CODE_SELECTOR == r->iret_cs);
  if (is_kernel) {
    apic_need_resched[core_id_get()] = true;
    return;
  }
  task_legacy_switch();
}

static void int_apic_reschedule(struct cpu_status *r) {
  apic_eoi();
  if (GDT_KERNEL_CODE_SELECTOR == r->iret_cs) {
    apic_need_resched[core_id_get()] = true;
    return;
  }
  task_legacy_switch();
}

// The ICR destination is a local APIC id, which is what core_id_get() returns.
void apic_send_reschedule_ipi(u8 target_apic_id) {
  apic_send_ipi(target_apic_id, APIC_VECTOR_RESCHEDULE);
}

#define APIC_ICR_SEND_PENDING (1u << 12)

// xAPIC: the ICR must not be rewritten, ICR_HIGH included, while the
// previous IPI is still being sent.
static void apic_icr_wait_idle(void) {
  while (apic_register_read(APIC_REGISTER_ICR_LOW) & APIC_ICR_SEND_PENDING) {
    __asm__ volatile("pause");
  }
}

void apic_send_ipi(u8 target_apic_id, u8 vector) {
  apic_icr_wait_idle();
  apic_register_write(APIC_REGISTER_ICR_HIGH, (u32)target_apic_id << 24);
  apic_register_write(APIC_REGISTER_ICR_LOW, APIC_ICR_ASSERT | vector);
}

static void int_tlb_shootdown(struct cpu_status *r) {
  (void)r;
  apic_eoi();
  tlb_quiesce();
}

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
  apic_icr_wait_idle();
  apic_register_write(APIC_REGISTER_ICR_LOW, APIC_ICR_ALL_BUT_SELF |
                                                 APIC_ICR_ASSERT |
                                                 APIC_VECTOR_RESCHEDULE);
}

void apic_timer_install(void) {
  handler_install(APIC_VECTOR_TIMER, int_apic_clock, 0);
  handler_install(APIC_VECTOR_RESCHEDULE, int_apic_reschedule, 0);
  handler_install(APIC_VECTOR_TLB_SHOOTDOWN, int_tlb_shootdown, 0);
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
