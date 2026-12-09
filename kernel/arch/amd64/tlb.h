// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TLB_H
#define TLB_H
#include <stdbool.h>
#include <typedefs.h>

// flush_tlb() reloads CR3 on the calling core only, so a kernel-half address
// whose frames change must not be remapped until every other core has too.

void tlb_core_online(void);
// Reloads CR3 if anything has been retired since this core last did.
void tlb_quiesce(void);
// tlb_idle_exit() flushes before the core can use a stale translation.
void tlb_idle_enter(void);
void tlb_idle_exit(void);
// First thing in an interrupt: one that ends the idle hlt runs its handler
// before tlb_idle_exit(), on a core no flush has waited for.
void tlb_interrupt_enter(void);

// Call after unmapping. The caller still flushes its own core before writing
// through the new mapping.
u32 tlb_retire(void);
bool tlb_retired_everywhere(u32 tag);
// The calling core's half of that question, which the above leaves out.
bool tlb_flushed_here(u32 tag);

struct mmu_directory;
// After changing or removing a user translation in `dir`: returns once no
// other core can still use the old one. The caller has flushed its own
// core. Safe with spinlocks held: every spin services shootdowns.
void tlb_shootdown(struct mmu_directory *dir);
// After removing kernel-half translations: returns once no core, this one
// included, can still use one. Safe with spinlocks held, as above.
void tlb_flush_everywhere(void);
#endif // TLB_H
