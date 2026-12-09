// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stddef.h>
#include <typedefs.h>

struct ACPISDTHeader {
  char Signature[4];
  u32 Length;
  u8 Revision;
  u8 Checksum;
  char OEMID[6];
  char OEMTableID[8];
  u32 OEMRevision;
  u32 CreatorID;
  u32 CreatorRevision;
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
  u32 PointerToOtherSDT[]; // (h.Length - sizeof(h)) / 4;
} __attribute__((packed));

struct RSDP_t {
  char Signature[8];
  u8 Checksum;
  char OEMID[6];
  u8 Revision;
  u32 RsdtAddress;
} __attribute__((packed));

// Maps the whole table, its length read from its own header.
void *acpi_map_table(paddr_t physical);
bool rsdt_find_signature(struct RSDT *rsdt, const char *signature, void **out);
bool rsdp_checksum(u8 *src, size_t size);
struct multiboot_tag;
// From the multiboot ACPI tag, else from a scan of the BIOS areas.
bool acpi_find_rsdp(struct multiboot_tag *tags, paddr_t *out);
// The RSDT's table with `signature`, mapped, or false if there is none.
bool acpi_find_table(struct multiboot_tag *tags, const char *signature,
                     void **out);
