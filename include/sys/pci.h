// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_PCI_H
#define SYS_PCI_H
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <typedefs.h>

// What the SYS_PCI_* calls exchange.

#define PCI_COMMAND_IO_SPACE (1u << 0)
#define PCI_COMMAND_MEMORY_SPACE (1u << 1)
#define PCI_COMMAND_BUS_MASTER (1u << 2)
#define PCI_COMMAND_INTERRUPT_DISABLE (1u << 10)
#define PCI_COMMAND_ALLOWED                                                    \
  (PCI_COMMAND_IO_SPACE | PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER |  \
   PCI_COMMAND_INTERRUPT_DISABLE)

enum pci_write_level {
  // Only the PCI_COMMAND_ALLOWED bits of the command register.
  PCI_WRITE_COMMAND = 0,
  // Also offsets 0x40 and up, outside the capabilities that reset the
  // function or move what it decodes.
  PCI_WRITE_DEVICE = 1,
};

enum pci_cache {
  PCI_CACHE_UNCACHED = 0,
};

#define PCI_DMA_LIMIT_32BIT 0xFFFFFFFFull
#define PCI_DMA_LIMIT_64BIT 0xFFFFFFFFFFFFFFFFull

enum pci_bar_type {
  PCI_BAR_NONE = 0,
  PCI_BAR_MEMORY,
  PCI_BAR_IO,
};

#define PCI_BAR_64BIT (1u << 0)
#define PCI_BAR_PREFETCHABLE (1u << 1)

struct pci_bar_info {
  u64 size; // bytes
  u8 type;  // enum pci_bar_type; the upper half of a 64-bit BAR is NONE
  u8 flags;
  u8 reserved[6];
};
_Static_assert(16 == sizeof(struct pci_bar_info), "pci_bar_info is ABI");

#define PCI_IRQ_NONE 0xFF

// What the device writes to raise the interrupt.
struct pci_msi_message {
  u64 address;
  u32 data;
  u32 reserved;
};
_Static_assert(16 == sizeof(struct pci_msi_message), "pci_msi_message is ABI");

struct pci_description {
  u16 vendor;
  u16 device;
  u8 class_code;
  u8 subclass;
  u8 prog_if;
  u8 revision;
  u8 irq_line; // PCI_IRQ_NONE if the function has no usable INTx line
  u8 header_type;
  u8 irq_pin;
  u8 reserved[5];
  struct pci_bar_info bars[6];
};
_Static_assert(16 == offsetof(struct pci_description, bars),
               "pci_description is ABI");
_Static_assert(112 == sizeof(struct pci_description), "pci_description is ABI");

struct pci_listing {
  u8 bus;
  u8 slot;
  u8 func;
  u8 reserved[5];
  struct pci_description description;
};
_Static_assert(8 == offsetof(struct pci_listing, description),
               "pci_listing is ABI");
_Static_assert(120 == sizeof(struct pci_listing), "pci_listing is ABI");

#ifndef KERNEL
#include <error.h>

// The SYS_PCI_* calls in syscalls.h, charging whatever this process
// allocates against.
err_t sa_pci_list(int bus_od, struct pci_listing *buf, u64 capacity,
                  u64 *out_total);
err_t sa_pci_open(int bus_od, u8 bus, u8 slot, u8 func, int *out_od);
err_t sa_pci_describe(int od, struct pci_description *out);
err_t sa_pci_config_read(int od, u16 offset, u8 width, u32 *out);
err_t sa_pci_config_write(int od, u16 offset, u8 width, u32 value);
err_t sa_pci_narrow(int od, enum pci_write_level level);
err_t sa_pci_open_bar(int od, u8 bar, u64 offset, u64 length,
                      enum pci_cache cache, int *out_od);
err_t sa_pci_open_irq(int od, int *out_od);
err_t sa_pci_open_msi(int od, u16 index, int *out_od,
                      struct pci_msi_message *out);
err_t sa_pci_dma_alloc(int od, u64 size, u64 addr_limit, int *out_od,
                       void **out_cpu, u64 *out_device);
// Lets the device behind `od` reach bytes [offset, offset + length) of the
// shared-memory object `shm`, backing every page of the range first.
// out_addresses[i] is where the device reaches page i of the range, and
// `capacity` entries must cover it: neighbours behind an IOMMU, the frames'
// own addresses without one. *out_od is the mapping: the device can reach
// the memory until it is closed, and the memory stays allocated that long.
// ERROR_NO_MEMORY if a page cannot be had below `addr_limit`.
err_t sa_pci_dma_map(int od, int shm, u64 offset, u64 length, u64 addr_limit,
                     int *out_od, u64 *out_addresses, u64 capacity);
#endif // KERNEL

#ifdef __cplusplus
}
#endif
#endif // SYS_PCI_H
