// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/msr.h>
#include <arch/amd64/smep.h>
#include <typedefs.h>

#define CPUID_EBX_SMEP (1 << 7)
#define CR4_SMEP (1 << 20)

void smep_enable(void) {
  struct cpuid_values values;
  cpuid(0, &values);
  if (values.eax < 7) {
    return;
  }
  cpuid(7, &values);
  if (!(values.ebx & CPUID_EBX_SMEP)) {
    return;
  }
  u64 cr4;
  __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
  __asm__ volatile("mov %0, %%cr4" : : "r"(cr4 | CR4_SMEP) : "memory");
}
