// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/acpi.h>
#include <log.h>
#include <mmu.h>
#include <multiboot2.h>
#include <string.h>

#define ACPI_MAP_FLAGS (MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT)

_Static_assert(sizeof(struct ACPISDTHeader) == 36, "ACPI table header");
_Static_assert(offsetof(struct ACPISDTHeader, length) == 4, "ACPI header");
_Static_assert(sizeof(struct processor_local_apic) == 6, "MADT type 0");
_Static_assert(sizeof(struct processor_io_apic) == 10, "MADT type 1");
_Static_assert(sizeof(struct interrupt_source_override) == 8, "MADT type 2");
_Static_assert(offsetof(struct madt_entry, local_apic) == 2, "MADT record");
_Static_assert(offsetof(struct MADT, entries) == 44, "MADT");
_Static_assert(sizeof(struct RSDT) == 36, "RSDT");
_Static_assert(sizeof(struct RSDP_t) == 20, "ACPI 1.0 RSDP");
_Static_assert(offsetof(struct RSDP_t, rsdt_address) == 16, "RSDP");

// mmu_map_frames() counts pages from the start of `physical`'s page
static size_t acpi_span(paddr_t physical, size_t length) {
  return (physical & 0xFFF) + length;
}

void *acpi_map_table(paddr_t physical) {
  struct ACPISDTHeader *h =
      mmu_map_frames(physical, acpi_span(physical, sizeof(*h)), ACPI_MAP_FLAGS);
  if (!h) {
    return NULL;
  }
  u32 length = h->length;
  mmu_unmap_frames(h, sizeof(*h), false);
  if (length < sizeof(*h)) {
    return NULL;
  }
  return mmu_map_frames(physical, acpi_span(physical, length), ACPI_MAP_FLAGS);
}

void acpi_unmap_table(void *table) {
  struct ACPISDTHeader *h = table;
  mmu_unmap_frames(table, h->length, false);
}

bool rsdt_find_signature(struct RSDT *rsdt, const char *signature, void **out) {
  int entries = (int)((rsdt->h.length - sizeof(rsdt->h)) / 4);

  const size_t length = strlen(signature);
  for (int i = 0; i < entries; i++) {
    paddr_t physical = rsdt->tables[i];
    struct ACPISDTHeader *h = mmu_map_frames(
        physical, acpi_span(physical, sizeof(*h)), ACPI_MAP_FLAGS);
    if (!h) {
      return false;
    }
    bool match = !strncmp(h->signature, signature, length);
    mmu_unmap_frames(h, sizeof(*h), false);
    if (match) {
      void *table = acpi_map_table(physical);
      if (!table) {
        return false;
      }
      ASSIGN_PTR(out, table);
      return true;
    }
  }

  return false;
}

bool acpi_checksum(u8 *src, size_t size) {
  u8 r = 0;
  for (size_t i = 0; i < size; i++, src++) {
    r += *src;
  }
  return (0 == r);
}

// uACPI wants the RSDP's physical address, and multiboot only hands over a
// copy. 64-byte alignment keeps the 36-byte copy inside one page.
static u8 rsdp_copy[64] __attribute__((aligned(64)));
static paddr_t rsdp_physical;

static bool rsdp_from_tags(struct multiboot_tag *tags, paddr_t *out) {
  struct multiboot_tag_old_acpi *found = NULL;
  for (struct multiboot_tag *tag = tags; tag->type != MULTIBOOT_TAG_TYPE_END;
       tag = (struct multiboot_tag *)((multiboot_uint8_t *)tag +
                                      ((tag->size + 7) & ~7u))) {
    // GRUB passes a revision-2 RSDP only as ACPI_NEW, and may pass both
    if (MULTIBOOT_TAG_TYPE_ACPI_NEW == tag->type) {
      found = (struct multiboot_tag_old_acpi *)tag;
      break;
    }
    if (MULTIBOOT_TAG_TYPE_ACPI_OLD == tag->type) {
      found = (struct multiboot_tag_old_acpi *)tag;
    }
  }
  if (!found || found->size < sizeof(*found) + sizeof(struct RSDP_t)) {
    return false;
  }
  if (!acpi_checksum(found->rsdp, sizeof(struct RSDP_t))) {
    return false;
  }
  size_t length = found->size - sizeof(*found);
  if (length > sizeof(rsdp_copy)) {
    length = sizeof(rsdp_copy);
  }
  memcpy(rsdp_copy, found->rsdp, length);
  return mmu_kernel_virtual_to_physical(rsdp_copy, out);
}

static bool rsdp_scan(paddr_t start, size_t length, paddr_t *out) {
  u8 *area = mmu_map_frames(start, acpi_span(start, length), MMU_FLAG_PRESENT);
  if (!area) {
    return false;
  }
  bool found = false;
  for (size_t i = 0; i + sizeof(struct RSDP_t) <= length; i += 16) {
    if (0 != memcmp(area + i, "RSD PTR ", 8)) {
      continue;
    }
    if (acpi_checksum(area + i, sizeof(struct RSDP_t))) {
      *out = start + i;
      found = true;
      break;
    }
  }
  mmu_unmap_frames(area, length, false);
  return found;
}

// kexec passes no ACPI tag; the spec puts the RSDP in these two areas
static bool rsdp_from_bios_area(paddr_t *out) {
  u8 *bda = mmu_map_frames(0, 0x1000, MMU_FLAG_PRESENT);
  if (!bda) {
    return false;
  }
  paddr_t ebda = (paddr_t)(*(u16 *)(bda + 0x40E)) << 4;
  mmu_unmap_frames(bda, 0x1000, false);
  if (ebda) {
    if (rsdp_scan(ebda, 1024, out)) {
      return true;
    }
  }
  return rsdp_scan(0xE0000, 0x20000, out);
}

bool acpi_find_rsdp(struct multiboot_tag *tags, paddr_t *out) {
  if (!rsdp_physical) {
    if (rsdp_from_tags(tags, &rsdp_physical)) {
      klog(LOG_NOTE, "ACPI: RSDP from multiboot");
    } else if (rsdp_from_bios_area(&rsdp_physical)) {
      klog(LOG_NOTE, "ACPI: RSDP at 0x%lx in the BIOS area", rsdp_physical);
    } else {
      return false;
    }
  }
  *out = rsdp_physical;
  return true;
}

bool acpi_find_table(struct multiboot_tag *tags, const char *signature,
                     void **out) {
  paddr_t physical;
  if (!acpi_find_rsdp(tags, &physical)) {
    return false;
  }
  struct RSDP_t *rsdp = mmu_map_frames(
      physical, acpi_span(physical, sizeof(*rsdp)), MMU_FLAG_PRESENT);
  if (!rsdp) {
    return false;
  }
  paddr_t rsdt_physical = rsdp->rsdt_address;
  mmu_unmap_frames(rsdp, sizeof(*rsdp), false);
  struct RSDT *rsdt = acpi_map_table(rsdt_physical);
  if (!rsdt) {
    return false;
  }
  u32 rsdt_length = rsdt->h.length;
  if (!acpi_checksum((u8 *)rsdt, rsdt_length)) {
    klog(LOG_WARN, "ACPI: RSDT at 0x%lx fails its checksum", rsdt_physical);
    mmu_unmap_frames(rsdt, rsdt_length, false);
    return false;
  }
  bool found = rsdt_find_signature(rsdt, signature, out);
  mmu_unmap_frames(rsdt, rsdt_length, false);
  return found;
}
