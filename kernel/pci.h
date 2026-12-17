// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef PCI_H
#define PCI_H
#include <error.h>
#include <object.h>
#include <stdbool.h>
#include <sys/pci.h>
#include <typedefs.h>
#include <ubuf.h>

// Records every function on the bus. Before anything can open one: sizing a
// BAR briefly leaves the device decoding a garbage range.
void pci_scan(void);
// For iommu_init(): the bus as it is now, not the boot record.
u32 pci_config_read_at(u8 bus, u8 slot, u8 func, u16 offset, u8 width);
void pci_config_write_at(u8 bus, u8 slot, u8 func, u16 offset, u8 width,
                         u32 value);
// The one OBJECT_TYPE_PCI_BUS, for pid 1, or NULL.
WARN_UNUSED struct object *pci_bus_object_create(struct object *alloc);
// From object_release(), on the function object's last reference.
void pci_function_close(struct object *obj);
// False when the function's DMA is untranslated, having done nothing.
// Otherwise returns once the device cannot reach the range.
WARN_UNUSED bool pci_dma_unmap(struct object *device, u64 address, u64 size);

WARN_UNUSED err_t pci_sys_list(int bus_od, struct ubuf buf, u64 capacity,
                               struct ubuf out_total);
WARN_UNUSED err_t pci_sys_open(int bus_od, u64 bus, u64 slot, u64 func,
                               struct ubuf out_od, int alloc_od);
WARN_UNUSED err_t pci_sys_describe(int od, struct ubuf out);
WARN_UNUSED err_t pci_sys_config_read(int od, u64 offset, u64 width,
                                      struct ubuf out);
WARN_UNUSED err_t pci_sys_config_write(int od, u64 offset, u64 width,
                                       u64 value);
WARN_UNUSED err_t pci_sys_narrow(int od, u64 level);
WARN_UNUSED err_t pci_sys_open_bar(int od, u64 bar, u64 offset, u64 length,
                                   u64 cache, struct ubuf out_od, int alloc_od);
WARN_UNUSED err_t pci_sys_open_irq(int od, struct ubuf out_od, int alloc_od);
WARN_UNUSED err_t pci_sys_open_msi(int od, u64 index, struct ubuf out_od,
                                   struct ubuf out_message, int alloc_od);
WARN_UNUSED err_t pci_sys_dma_alloc(int od, u64 size, u64 addr_limit,
                                    struct ubuf out_od, struct ubuf out_cpu,
                                    struct ubuf out_device, int alloc_od);
WARN_UNUSED err_t pci_sys_dma_map(int od, int shm_od, u64 offset, u64 length,
                                  u64 addr_limit, struct ubuf out_od,
                                  struct ubuf out_addresses, u64 capacity,
                                  int alloc_od);

#endif // PCI_H
