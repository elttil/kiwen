// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/acpi.h>
#include <arch/amd64/hpet.h>
#include <arch/amd64/msr.h>
#include <log.h>
#include <mmu.h>
#include <panic.h>

#include <kprintf.h>

struct address_structure {
  u8 address_space_id; // 0 - system memory, 1 - system I/O
  u8 register_bit_width;
  u8 register_bit_offset;
  u8 reserved;
  u64 address;
} __attribute__((packed));

struct HPET {
  struct ACPISDTHeader h;
  u8 hardware_rev_id;
  u8 comparator_count : 5;
  u8 counter_size : 1;
  u8 reserved : 1;
  u8 legacy_replacement : 1;
  u16 pci_vendor_id;
  struct address_structure address;
  u8 hpet_number;
  u16 minimum_tick;
  u8 page_protection;
} __attribute__((packed));
_Static_assert(sizeof(struct address_structure) == 12, "ACPI GAS");
_Static_assert(sizeof(struct HPET) == 56, "ACPI HPET table");
_Static_assert(offsetof(struct HPET, address) == 40, "ACPI HPET table");

// TODO: find why this miscompiles at -O3 with LTO instead of pinning -O0
__attribute__((optimize("-O0"))) u64
hpet_get_tsc_mhz(struct multiboot_tag *tags) {
  struct HPET *hpet;
  if (!acpi_find_table(tags, "HPET", (void **)&hpet)) {
    return 0;
  }
  struct address_structure address = hpet->address;
  u16 minimum_tick = hpet->minimum_tick;
  acpi_unmap_table(hpet);
  if (1 == address.address_space_id) {
    klog(LOG_WARN, "TODO: HPET in system I/O space is not supported");
    return 0;
  }

  volatile void *virtual =
      mmu_map_frames(address.address, PAGE_SIZE,
                     MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT);
  if (!virtual) {
    klog(LOG_WARN, "HPET: cannot map registers at %lx", address.address);
    return 0;
  }

  volatile u64 *main_counter = (volatile u64 *)((volatile u8 *)virtual + 0x0F0);
  volatile u64 *cfg = (volatile u64 *)((volatile u8 *)virtual + 0x010);

  u64 cap = *(volatile u64 *)virtual;
  u32 COUNTER_CLK_PERIOD = (u32)(cap >> 32);
  // In femtoseconds; the spec allows (0, 100 ns].
  if (0 == COUNTER_CLK_PERIOD || COUNTER_CLK_PERIOD > 100000000) {
    panic("HPET: counter period %u fs is outside the spec", COUNTER_CLK_PERIOD);
  }

  *cfg &= ~((u64)(1 << 0));

  *main_counter = minimum_tick;
  volatile u64 start = *main_counter;

  *cfg |= ((u64)(1 << 0));

  volatile u64 s = rdtsc();

  for (volatile int i = 0; i < 1000000; i++)
    ;

  *cfg &= ~((u64)(1 << 0));
  volatile u64 end = *main_counter;

  volatile u64 d = rdtsc();
  u64 diff_tsc = d - s;
  u64 diff_nanoseconds = (end - start) * COUNTER_CLK_PERIOD / 1000000;
  if (0 == diff_nanoseconds) {
    panic("HPET: main counter went from %lx to %lx while enabled", start, end);
  }

  u64 mhz = (diff_tsc * 1000) / diff_nanoseconds;

  mmu_unmap_frames((void *)(vaddr_t)virtual, PAGE_SIZE, false);
  return mhz;
}
