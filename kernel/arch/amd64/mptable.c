// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/acpi.h>
#include <arch/amd64/mptable.h>
#include <log.h>
#include <mmu.h>
#include <panic.h>
#include <string.h>

struct mp_floating_pointer {
  char signature[4];
  u32 config_table;
  u8 length;
  u8 spec_revision;
  u8 checksum;
  u8 features[5];
} __attribute__((packed));
_Static_assert(sizeof(struct mp_floating_pointer) == 16, "MP floating pointer");

struct mp_config_table {
  char signature[4];
  u16 base_table_length;
  u8 spec_revision;
  u8 checksum;
  char oem_id[8];
  char product_id[12];
  u32 oem_table;
  u16 oem_table_size;
  u16 entry_count;
  u32 local_apic_address;
  u16 extended_table_length;
  u8 extended_table_checksum;
  u8 reserved;
} __attribute__((packed));
_Static_assert(sizeof(struct mp_config_table) == 44, "MP config table header");

#define MP_ENTRY_PROCESSOR 0
#define MP_ENTRY_BUS 1
#define MP_ENTRY_IOAPIC 2
#define MP_ENTRY_IO_INTERRUPT 3
#define MP_ENTRY_LOCAL_INTERRUPT 4

struct mp_bus {
  u8 type;
  u8 bus_id;
  char bus_type[6];
} __attribute__((packed));
_Static_assert(sizeof(struct mp_bus) == 8, "MP bus entry");

struct mp_io_interrupt {
  u8 type;
  u8 interrupt_type;
  u16 flags;
  u8 source_bus;
  u8 source_irq;
  u8 ioapic_id;
  u8 ioapic_pin;
} __attribute__((packed));
_Static_assert(sizeof(struct mp_io_interrupt) == 8, "MP I/O interrupt entry");

#define MP_INTERRUPT_INT 0

#define MP_POLARITY(flags) ((flags) & 3)
#define MP_TRIGGER(flags) (((flags) >> 2) & 3)
#define MP_FLAG_CONFORMS 0
#define MP_POLARITY_LOW 3
#define MP_TRIGGER_LEVEL 3

static struct mp_config_table *config;
static bool is_pci_bus[256];

static struct mp_floating_pointer *mp_scan(paddr_t start, size_t length) {
  u8 *area = mmu_map_frames(start, (start & 0xFFF) + length, MMU_FLAG_PRESENT);
  if (!area) {
    return NULL;
  }
  for (size_t i = 0; i + sizeof(struct mp_floating_pointer) <= length;
       i += 16) {
    struct mp_floating_pointer *p = (struct mp_floating_pointer *)(area + i);
    if (0 != memcmp(p->signature, "_MP_", 4)) {
      continue;
    }
    if (0 == p->length || i + p->length * 16 > length) {
      continue;
    }
    if (acpi_checksum((u8 *)p, p->length * 16)) {
      return p;
    }
  }
  mmu_unmap_frames(area, length, false);
  return NULL;
}

static struct mp_floating_pointer *mp_find(void) {
  u8 *bda = mmu_map_frames(0, 0x1000, MMU_FLAG_PRESENT);
  if (!bda) {
    return NULL;
  }
  paddr_t ebda = (paddr_t)(*(u16 *)(bda + 0x40E)) << 4;
  u64 base_kb = *(u16 *)(bda + 0x413);
  mmu_unmap_frames(bda, 0x1000, false);

  struct mp_floating_pointer *p = NULL;
  if (ebda) {
    p = mp_scan(ebda, 1024);
  }
  if (!p && base_kb) {
    p = mp_scan(base_kb * 1024 - 1024, 1024);
  }
  if (!p) {
    p = mp_scan(0xF0000, 0x10000);
  }
  return p;
}

static struct mp_config_table *mp_map_config(paddr_t physical) {
  size_t span = (physical & 0xFFF) + sizeof(struct mp_config_table);
  struct mp_config_table *h = mmu_map_frames(physical, span, MMU_FLAG_PRESENT);
  if (!h) {
    return NULL;
  }
  u16 length = h->base_table_length;
  mmu_unmap_frames(h, sizeof(*h), false);
  if (length < sizeof(*h)) {
    return NULL;
  }
  h = mmu_map_frames(physical, (physical & 0xFFF) + length, MMU_FLAG_PRESENT);
  if (!h) {
    return NULL;
  }
  if (0 != memcmp(h->signature, "PCMP", 4)) {
    mmu_unmap_frames(h, length, false);
    return NULL;
  }
  if (!acpi_checksum((u8 *)h, length)) {
    mmu_unmap_frames(h, length, false);
    return NULL;
  }
  return h;
}

static size_t mp_entry_size(u8 type) {
  switch (type) {
  case MP_ENTRY_PROCESSOR:
    return 20;
  case MP_ENTRY_BUS:
  case MP_ENTRY_IOAPIC:
  case MP_ENTRY_IO_INTERRUPT:
  case MP_ENTRY_LOCAL_INTERRUPT:
    return 8;
  default:
    panic("mptable: base table entry of unknown type %u", type);
  }
}

#define FOR_EACH_MP_ENTRY(e)                                                   \
  for (u8 *e = (u8 *)(config + 1),                                             \
          *end_ = (u8 *)config + config->base_table_length;                    \
       e < end_; e += mp_entry_size(*e))

bool mptable_init(void) {
  struct mp_floating_pointer *p = mp_find();
  if (!p) {
    klog(LOG_NOTE, "mptable: no MP floating pointer structure found");
    return false;
  }
  if (0 != p->features[0]) {
    klog(LOG_NOTE,
         "mptable: firmware uses MP default configuration %d, no table",
         p->features[0]);
    return false;
  }
  if (0 == p->config_table) {
    klog(LOG_NOTE, "mptable: floating pointer has no configuration table");
    return false;
  }
  config = mp_map_config(p->config_table);
  if (!config) {
    klog(LOG_NOTE, "mptable: configuration table at %x is invalid",
         p->config_table);
    return false;
  }

  u64 pci_interrupts = 0;
  FOR_EACH_MP_ENTRY(e) {
    if (MP_ENTRY_BUS == *e) {
      struct mp_bus *b = (struct mp_bus *)e;
      is_pci_bus[b->bus_id] = (0 == memcmp(b->bus_type, "PCI", 3));
    } else if (MP_ENTRY_IO_INTERRUPT == *e) {
      struct mp_io_interrupt *i = (struct mp_io_interrupt *)e;
      pci_interrupts += is_pci_bus[i->source_bus];
    }
  }
  klog(LOG_SUCCESS, "MP table: %d PCI interrupt entries", (int)pci_interrupts);
  return true;
}

bool mptable_pci_irq(u8 bus, u8 device, u8 interrupt_pin, struct mp_irq *out) {
  if (!config || 0 == interrupt_pin || interrupt_pin > 4) {
    return false;
  }
  FOR_EACH_MP_ENTRY(e) {
    if (MP_ENTRY_IO_INTERRUPT != *e) {
      continue;
    }
    struct mp_io_interrupt *i = (struct mp_io_interrupt *)e;
    // A PCI source IRQ is the device number in bits 2-6, INTA-INTD in 0-1
    if (MP_INTERRUPT_INT != i->interrupt_type || !is_pci_bus[i->source_bus] ||
        bus != i->source_bus || device != ((i->source_irq >> 2) & 0x1F) ||
        interrupt_pin - 1 != (i->source_irq & 3)) {
      continue;
    }
    out->ioapic_id = i->ioapic_id;
    out->ioapic_pin = i->ioapic_pin;
    // "Conforms to bus" is active-low, level-triggered for PCI
    out->active_low = MP_FLAG_CONFORMS == MP_POLARITY(i->flags) ||
                      MP_POLARITY_LOW == MP_POLARITY(i->flags);
    out->level = MP_FLAG_CONFORMS == MP_TRIGGER(i->flags) ||
                 MP_TRIGGER_LEVEL == MP_TRIGGER(i->flags);
    return true;
  }
  return false;
}
