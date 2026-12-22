// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/cpu.h>
#include <arch/amd64/msr.h>
#include <log.h>
#include <string.h>
#include <typedefs.h>

// Source: https://wiki.osdev.org/CPUID#CPU_Vendor_ID_String
#define CPUID_VENDOR_AMD "AuthenticAMD"
// Early engineering samples of AMD K5 processor
#define CPUID_VENDOR_AMD_OLD "AMDisbetter!"
#define CPUID_VENDOR_INTEL "GenuineIntel"

enum cpu_vendor {
  CPU_VENDOR_UNKNOWN,
  CPU_VENDOR_AMD,
  CPU_VENDOR_INTEL,
};

static enum cpu_vendor cpu_vendor = CPU_VENDOR_UNKNOWN;

bool cpu_is_amd(void) {
  return CPU_VENDOR_AMD == cpu_vendor;
}

bool cpu_is_intel(void) {
  return CPU_VENDOR_INTEL == cpu_vendor;
}

void cpu_init_values(void) {
  struct cpuid_values values;
  cpuid(0, &values);

  char vendor_string[12 + 1] = {0};
  memcpy(vendor_string + sizeof(u32) * 0, &values.ebx, sizeof(u32));
  memcpy(vendor_string + sizeof(u32) * 1, &values.edx, sizeof(u32));
  memcpy(vendor_string + sizeof(u32) * 2, &values.ecx, sizeof(u32));
  klog(LOG_NOTE, "CPU Vendor string: %s", vendor_string);

  if (0 == strcmp(vendor_string, CPUID_VENDOR_AMD)) {
    cpu_vendor = CPU_VENDOR_AMD;
    klog(LOG_NOTE, "CPU Vendor is: AMD");
  } else if (0 == strcmp(vendor_string, CPUID_VENDOR_AMD_OLD)) {
    cpu_vendor = CPU_VENDOR_AMD;
    klog(LOG_NOTE, "CPU Vendor is: AMD");
  } else if (0 == strcmp(vendor_string, CPUID_VENDOR_INTEL)) {
    cpu_vendor = CPU_VENDOR_INTEL;
    klog(LOG_NOTE, "CPU Vendor is: Intel");
  } else {
    klog(LOG_NOTE, "CPU Vendor is unknown");
  }
}
