// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/acpi.h>
#include <arch/amd64/ioapic.h>
#include <error.h>
#include <kmalloc.h>
#include <kprintf.h>
#include <lock.h>
#include <mmu.h>

#define IOAPICVER 0x01

#define IOREGSEL 0x0
#define IOREGWIN 0x4

struct ioapic {
  u8 id;
  u32 physical_address;
  u32 gsi_base;
  u32 max_entry;

  volatile u32 *base;
  lock_t lock;
  struct ioapic *next;
};

static struct ioapic *ioapics = NULL;

static struct ioapic *get_from_id(u8 id) {
  struct ioapic *entry = ioapics;
  for (; entry; entry = entry->next) {
    if (entry->id == id) {
      return entry;
    }
  }
  return NULL;
}

static void ioapic_write32(volatile u32 *apic_base, u8 offset, u32 val) {
  apic_base[IOREGSEL] = offset;
  apic_base[IOREGWIN] = val;
}

static u32 ioapic_read32(volatile u32 *apic_base, u8 offset) {
  apic_base[IOREGSEL] = offset;
  return apic_base[IOREGWIN];
}

static u64 ioapic_read_irq(volatile u32 *apic_base, u8 offset) {
  u32 low = ioapic_read32(apic_base, (u8)(offset * 2 + 0x10));
  u32 high = ioapic_read32(apic_base, (u8)(offset * 2 + 0x11));
  return (((u64)high) << 32) | (u64)low;
}

static void ioapic_write_irq(volatile u32 *apic_base, u8 offset, u64 val) {
  u32 low = (u32)val;
  u32 high = (u32)(val >> 32);
  ioapic_write32(apic_base, (u8)(offset * 2 + 0x10), low);
  ioapic_write32(apic_base, (u8)(offset * 2 + 0x11), high);
}

struct irq_entry {
  u64 vector : 8;
  u64 delivery_mode : 3;
  u64 destination_mode : 1;
  u64 delivery_status : 1;
  u64 pin_polarity : 1;
  u64 remote_IRR : 1;
  u64 trigger_mode : 1;
  u64 mask : 1;
  u64 reserved : 39;
  u64 destination : 8;
};

bool ioapic_from_gsi(u32 gsi, u8 *id, u8 *num) {
  for (struct ioapic *p = ioapics; p; p = p->next) {
    if (gsi >= p->gsi_base && gsi - p->gsi_base <= p->max_entry) {
      *id = p->id;
      *num = (u8)(gsi - p->gsi_base);
      return true;
    }
  }
  return false;
}

#define ISA_IRQS 16
static struct {
  bool present;
  u32 gsi;
  u16 flags;
} isa_overrides[ISA_IRQS];

// MPS INTI flags: polarity in bits 0-1, trigger in bits 2-3; 0 is "conforms
// to the bus", which for ISA is active high and edge.
bool ioapic_from_isa_irq(u8 irq, u8 *id, u8 *num, bool *active_low,
                         bool *level) {
  if (irq >= ISA_IRQS) {
    return false;
  }
  u32 gsi = irq;
  *active_low = false;
  *level = false;
  if (isa_overrides[irq].present) {
    gsi = isa_overrides[irq].gsi;
    *active_low = 3 == (isa_overrides[irq].flags & 3);
    *level = 3 == ((isa_overrides[irq].flags >> 2) & 3);
  }
  return ioapic_from_gsi(gsi, id, num);
}

bool ioapic_gsi(u8 id, u8 num, u32 *gsi) {
  struct ioapic *p = get_from_id(id);
  if (!p || num > p->max_entry) {
    return false;
  }
  *gsi = p->gsi_base + num;
  return true;
}

void ioapic_set_mask_irq(u8 id, u8 num, bool mask) {
  struct ioapic *p = get_from_id(id);
  if (!p) {
    return;
  }
  u64 t;
  lock_acquire(&p->lock);
  t = ioapic_read_irq(p->base, num);
  if (mask) {
    t |= (1 << 16);
  } else {
    t &= ~((u64)1 << 16);
  }
  ioapic_write_irq(p->base, num, t);
  lock_release(&p->lock);
}

void ioapic_handler_install(u8 id, u8 num, bool active_low, bool level,
                            interrupt_handler handler, u8 dpl) {
  struct ioapic *p = get_from_id(id);
  if (!p) {
    return;
  }

  u32 vector = 0x20 + p->gsi_base + num;
  handler_install((u8)vector, handler, dpl);
  struct irq_entry entry = {0};
  sa_assert_check(sizeof(entry) == sizeof(u64));
  entry.vector = (u8)vector;
  entry.delivery_mode = 0;
  entry.destination_mode = 0;
  entry.delivery_status = 0;
  entry.pin_polarity = active_low;
  entry.remote_IRR = 0;
  entry.trigger_mode = level;
  entry.mask = 0;
  entry.reserved = 0;
  entry.destination = 0; // Just send everything to core 0
  u64 t;
  memcpy(&t, &entry, sizeof(t));
  lock_acquire(&p->lock);
  ioapic_write_irq(p->base, num, t);
  lock_release(&p->lock);
}

static bool ioapic_add(struct processor_io_apic *e, struct object *alloc) {
  struct ioapic *entry = kmalloc_from(alloc, sizeof(struct ioapic));
  if (!entry) {
    return false;
  }

  entry->id = e->id;
  entry->physical_address = e->address;
  entry->gsi_base = e->gsi_base;

  entry->base = mmu_map_frames(entry->physical_address, 0x1000,
                               MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT);
  if (!entry->base) {
    kfree(entry);
    return false;
  }

  lock_release(&entry->lock);
  entry->max_entry = (ioapic_read32(entry->base, IOAPICVER) >> 16) & 0xFF;

  entry->next = ioapics;
  ioapics = entry;

  for (u32 i = 0; i <= entry->max_entry; i++) {
    ioapic_set_mask_irq(entry->id, (u8)i, true);
  }
  return true;
}

void ioapic_init(struct multiboot_tag *tags, struct object *alloc) {
  struct MADT *madt;
  if (!acpi_find_table(tags, "APIC", (void **)&madt)) {
    return;
  }
  // One advance per entry, in the increment clause. Advancing inside the
  // if-block as well reads apic_processor_id out of the *following* MADT
  // record - a different entry type with a different layout and
  // record_length - and skips however many real entries the second
  // advance lands past.
  for (struct madt_entry *p = madt->entries;
       ((vaddr_t)p - (vaddr_t)madt) < madt->h.length && p->record_length >= 2;
       p = (struct madt_entry *)((vaddr_t)p + p->record_length)) {
    // Flags bit 0 is "enabled": firmware lists absent sockets too, and an
    // INIT/SIPI to an APIC id nobody has leaves smp_lock2 held forever.
    if (1 == p->entry_type) {
      struct processor_io_apic *t = &p->io_apic;
      sa_assert_check(ioapic_add(t, alloc));
    }
    if (2 == p->entry_type && 0 == p->override.bus &&
        p->override.source < ISA_IRQS) {
      isa_overrides[p->override.source].present = true;
      isa_overrides[p->override.source].gsi = p->override.gsi;
      isa_overrides[p->override.source].flags = p->override.flags;
    }
  }
}
