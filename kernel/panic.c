// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/apic.h>
#include <arch/amd64/smp.h>
#include <atomic.h>
#include <kprintf.h>
#include <log.h>
#include <panic.h>
#include <stdarg.h>
#include <timer.h>

static u32 panic_claimed;
static u32 panic_owner = ~(u32)0;
static u32 panic_cores_stopped;
static u32 panic_cores_asked;

bool panic_in_progress(void) {
  return 0 != atomic_load_u32(&panic_claimed);
}

// Whether this core owns the panic from here on. True exactly once per
// core, and true again for the owner re-entering through panic() after
// panic_begin() - which is what lets a fault handler stop the other
// cores before printing and still finish through panic().
//
// A loser that arrives between the winner's two stores reads an owner
// of ~0 and so answers false, which is the safe way round.
static bool panic_claim(void) {
  if (0 != atomic_fetch_or_u32(&panic_claimed, 1)) {
    return (u32)core_id_get() == atomic_load_u32(&panic_owner);
  }
  atomic_store_u32(&panic_owner, (u32)core_id_get());
  return true;
}

void panic_halt_forever(void) {
  // A loop, not one hlt: an SMI or an NMI resumes execution past a
  // single one even with interrupts masked.
  for (;;) {
    __asm__ volatile("cli; hlt");
  }
}

void panic_acknowledge_stop(void) {
  atomic_fetch_add_u32(&panic_cores_stopped, 1);
}

// Long enough for a core that is going to take the NMI to have taken
// it. Only buys a dump that is not interleaved with another core's
// logging, so a wall-clock bound is the right shape - nothing here
// knows how many cores booted, and a core that has not answered by now
// is one that cannot.
#define PANIC_STOP_SETTLE_MS 50

void panic_begin(void) {
  __asm__ volatile("cli");
  if (!panic_claim()) {
    panic_halt_forever();
  }
  if (0 != atomic_fetch_or_u32(&panic_cores_asked, 1)) {
    return; // this core has already stopped the others
  }

  // One line before the stop, so a shootdown that somehow goes wrong
  // still leaves a trace of having got this far.
  kprintf("\n=== KERNEL PANIC on core %d ===\n", core_id_get());

  apic_send_nmi_all_but_self();

  // timer_get_ms() is rdtsc arithmetic with no lock of its own, which
  // is why it is safe to call from here.
  // timer_get_ms() stays 0 until timer_init(), so this loop would never end
  if (0 != timer_get_tsc_mhz()) {
    u64 deadline = timer_get_ms() + PANIC_STOP_SETTLE_MS;
    while (timer_get_ms() < deadline) {
      __asm__ volatile("pause");
    }
  }

  // Anything the stop froze mid-print still owns the serial lock and never
  // will give it back, so take it - without this every dump below
  // deadlocks on it.
  kprintf_panic_force_unlock();
}

void panic(const char *fmt, ...) {
  // Idempotent: a fault handler that already called this to quieten
  // the machine before its own dump just carries on here.
  panic_begin();

  // Only now that nothing else is logging: this is the one output that
  // cannot be produced again by trying the same thing twice.
  log_enable_screen(true);
  kprintf("=== KERNEL PANIC on core %d ===\n", core_id_get());
  kprintf("cores stopped: %d\n", (int)atomic_load_u32(&panic_cores_stopped));

  va_list args;
  va_start(args, fmt);
  vkprintf(fmt, args);
  va_end(args);
  kprintf("\n");

  task_debug_dump_cores();
  dump_backtrace(300);
  kprintf("=== halted; power cycle to reset ===\n");

  panic_halt_forever();
}
