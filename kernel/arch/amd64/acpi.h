// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

struct ACPISDTHeader {
  char signature[4];
  u32 length;
  u8 revision;
  u8 checksum;
  char oem_id[6];
  char oem_table_id[8];
  u32 oem_revision;
  u32 creator_id;
  u32 creator_revision;
} __attribute__((packed));

struct processor_local_apic {
  u8 apic_processor_id;
  u8 apic_id;
  u32 flags;
} __attribute__((packed));

struct processor_io_apic {
  u8 id;
  u8 reserved;
  u32 address;
  u32 gsi_base;
} __attribute__((packed));

struct interrupt_source_override {
  u8 bus;
  u8 source;
  u32 gsi;
  u16 flags;
} __attribute__((packed));

struct madt_entry {
  u8 entry_type;
  u8 record_length;
  union {
    struct processor_local_apic local_apic;
    struct processor_io_apic io_apic;
    struct interrupt_source_override override;
  };
};

struct MADT {
  struct ACPISDTHeader h;
  u32 local_apic_address;
  u32 flags;
  struct madt_entry entries[];
} __attribute__((packed));

struct RSDT {
  struct ACPISDTHeader h;
  u32 tables[];
} __attribute__((packed));

struct RSDP_t {
  char signature[8];
  u8 checksum;
  char oem_id[6];
  u8 revision;
  u32 rsdt_address;
} __attribute__((packed));

// Maps the whole table, its length read from its own header.
void *acpi_map_table(paddr_t physical);
void acpi_unmap_table(void *table);
bool rsdt_find_signature(struct RSDT *rsdt, const char *signature, void **out);
bool acpi_checksum(u8 *src, size_t size);
struct multiboot_tag;
// From the multiboot ACPI tag, else from a scan of the BIOS areas.
bool acpi_find_rsdp(struct multiboot_tag *tags, paddr_t *out);
// The RSDT's table with `signature`, mapped, or false if there is none.
bool acpi_find_table(struct multiboot_tag *tags, const char *signature,
                     void **out);
