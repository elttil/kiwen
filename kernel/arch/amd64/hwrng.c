// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/msr.h>
#include <hwrng.h>
#include <io.h>

#define CPUID_RDRAND (1 << 30)

static bool rdrand_is_available = false;

static bool has_rdrand(void) {
  struct cpuid_values values;
  cpuid(1, &values);
  return (0 != (values.ecx & CPUID_RDRAND));
}

bool hwrng_init(void) {
  return (rdrand_is_available = has_rdrand());
}

bool hwrng_get(u64 *output) {
  if (!output) {
    return false;
  }
  if (rdrand_is_available) {
    return rdrand(output);
  }
  return false;
}
