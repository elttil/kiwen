// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/apic.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/tlb.h>
#include <atomic.h>

void flush_tlb(void);

static volatile u64 tlb_epoch = 1;
static volatile u32 core_flushed[MAX_CORES];
static volatile bool core_online[MAX_CORES];
static volatile bool core_idle[MAX_CORES];

// The epoch is read before the reload: a retirement that lands after the
// read but before the reload is then not claimed as flushed.
static void flush_now(u8 core) {
  u32 epoch = (u32)tlb_epoch;
  flush_tlb();
  core_flushed[core] = epoch;
}

// False until a core is online, when gs holds no core id to read.
static volatile bool any_core_online;

void tlb_core_online(void) {
  u8 core = core_id_get();
  flush_now(core);
  core_online[core] = true;
  any_core_online = true;
}

void tlb_quiesce(void) {
  u8 core = core_id_get();
  if (core_flushed[core] != (u32)tlb_epoch) {
    flush_now(core);
  }
}

void tlb_idle_enter(void) {
  core_idle[core_id_get()] = true;
}

// Not idle before the epoch check: a core that reads this one as idle has
// already advanced tlb_epoch, so tlb_quiesce() flushes.
void tlb_idle_exit(void) {
  u8 core = core_id_get();
  core_idle[core] = false;
  atomic_fence();
  tlb_quiesce();
}

void tlb_interrupt_enter(void) {
  if (!any_core_online) {
    return;
  }
  u8 core = core_id_get();
  if (core_idle[core]) {
    core_idle[core] = false;
    atomic_fence();
    tlb_quiesce();
  }
}

u32 tlb_retire(void) {
  return (u32)(atomic_fetch_add_u64(&tlb_epoch, 1) + 1);
}

static bool behind(u8 c, u32 tag) {
  return (i32)(core_flushed[c] - tag) < 0;
}

bool tlb_retired_everywhere(u32 tag) {
  u8 self = core_id_get();
  for (u8 c = 0; c < MAX_CORES; c++) {
    if (c == self || !core_online[c] || core_idle[c]) {
      continue;
    }
    if (behind(c, tag)) {
      return false;
    }
  }
  return true;
}

// Non-zero while some core waits in tlb_shootdown(). Spinlock and ticket
// lock spins read it, so a core spinning with interrupts masked still
// flushes for a waiter that holds the lock it wants.
volatile u32 tlb_shootdown_waiters;

bool tlb_flushed_here(u32 tag) {
  return !behind(core_id_get(), tag);
}

// A NULL `dir` is the kernel half, which every core has mapped.
static bool must_flush(u8 c, struct mmu_directory *dir) {
  if (!core_online[c] || core_idle[c]) {
    return false;
  }
  return !dir || __atomic_load_n(&kernel_threads[c].active_directory,
                                 __ATOMIC_RELAXED) == dir;
}

void tlb_shootdown(struct mmu_directory *dir) {
  u8 self = core_id_get();
  // Advance tlb_epoch before reading core_idle[] so a core leaving idle
  // sees the new epoch even if targets == 0.
  u32 tag = tlb_retire();
  u64 targets = 0;
  for (u8 c = 0; c < MAX_CORES; c++) {
    if (c != self && must_flush(c, dir)) {
      targets |= (u64)1 << c;
    }
  }
  if (0 == targets) {
    return;
  }

  atomic_fetch_add_u32(&tlb_shootdown_waiters, 1);
  for (u8 c = 0; c < MAX_CORES; c++) {
    if (targets & ((u64)1 << c)) {
      apic_send_ipi(c, APIC_VECTOR_TLB_SHOOTDOWN);
    }
  }
  for (;;) {
    bool done = true;
    for (u8 c = 0; c < MAX_CORES; c++) {
      if ((targets & ((u64)1 << c)) && must_flush(c, dir) && behind(c, tag)) {
        done = false;
      }
    }
    if (done) {
      break;
    }
    // Another core may be waiting on this one.
    tlb_quiesce();
    __asm__ volatile("pause");
  }
  atomic_fetch_sub_u32(&tlb_shootdown_waiters, 1);
}

void tlb_flush_everywhere(void) {
  u32 tag = tlb_retire();
  // Again for a core that left idle after the targets were chosen.
  do {
    tlb_shootdown(NULL);
  } while (!tlb_retired_everywhere(tag));
  tlb_quiesce();
}
