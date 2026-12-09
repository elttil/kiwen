// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Anton Kling <anton@kling.gg>
#include <arch/amd64/msr.h>
#include <arch/amd64/smap.h>
#include <stdbool.h>

#include <kprintf.h>

void asm_smap_enable(void);
void asm_smap_disable(void);

#define CPUID_EBX_SMAP (1 << 20)

// TODO: nothing calls smap_init() or smap_set(), so CR4.SMAP is never set;
// has_smap() also reads leaf 7 without checking the maximum leaf
static bool has_smap(void) {
  struct cpuid_values values;
  cpuid(7, &values);
  return (0 != (values.ebx & CPUID_EBX_SMAP));
}

static bool smap_available;

void smap_init(void) {
  smap_available = has_smap();
}

void smap_set(bool flag) {
  if (!smap_available) {
    return;
  }
  if (flag) {
    asm_smap_enable();
  } else {
    asm_smap_disable();
  }
}
