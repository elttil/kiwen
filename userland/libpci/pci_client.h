// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef PCI_CLIENT_H
#define PCI_CLIENT_H
#include <error.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/pci.h>
#include <typedefs.h>

// A driver's one PCI function, over the SYS_PCI_* calls (sys/pci.h). init
// mounts the function object before exec at the path the driver's unit
// names, so that name is the whole device.

struct pci_dma {
  void *virt;
  u64 device_addr; // where the device reaches it, not dereferenceable here
  u64 size;        // what the kernel actually allocated, >= the request
  int od;          // the mapping's backing capability, kept open
};

struct pci_device {
  int od;
  bool described;
  struct pci_description description;
  void *bar[6];     // NULL until pci_map_bar()
  int ioport[6];    // 0 until pci_open_ioport()
  int irq;          // -1 until pci_open_interrupt()
};

// `path` names the function object in this process's mount table.
WARN_UNUSED err_t pci_open(struct pci_device *device, const char *path);

WARN_UNUSED err_t pci_describe(struct pci_device *device,
                               const struct pci_description **out);

// Offset must be width-aligned and below 256.
WARN_UNUSED err_t pci_read8(struct pci_device *device, u8 offset, u8 *out);
WARN_UNUSED err_t pci_read16(struct pci_device *device, u8 offset, u16 *out);
WARN_UNUSED err_t pci_read32(struct pci_device *device, u8 offset, u32 *out);

// Read-modify-write of the command register, the only config register a
// driver may write: PCI_COMMAND_ALLOWED bits only. Bits named in neither
// argument keep whatever firmware left them as.
WARN_UNUSED err_t pci_command_set(struct pci_device *device, u16 set,
                                  u16 clear);

// Memory BARs only - a device with its registers in I/O space has
// nothing to mmap, use pci_open_ioport(). Maps the whole BAR, once.
WARN_UNUSED err_t pci_map_bar(struct pci_device *device, u8 index, void **out);
WARN_UNUSED err_t pci_unmap_bar(struct pci_device *device, u8 index);
WARN_UNUSED err_t pci_bar_size(struct pci_device *device, u8 index, u64 *out);
// A fresh mapping on every call, owned by the caller. offset must be
// page-aligned and the range must lie within the BAR.
WARN_UNUSED err_t pci_map_bar_range(struct pci_device *device, u8 index,
                                    size_t offset, size_t length, void **out);
// A new od for just that range of the BAR, to hand to another process.
WARN_UNUSED err_t pci_bar_subrange(struct pci_device *device, u8 index,
                                   size_t offset, size_t length, int *out_od);

// One port-range capability covering a whole I/O BAR, reached with
// sa_io_port_read_at()/sa_io_port_write_at(). out_ioport may be NULL; the
// handle keeps it either way.
WARN_UNUSED err_t pci_open_ioport(struct pci_device *device, u8 index,
                                  int *out_ioport);

// Zeroed and mapped, wholly below addr_limit as the device sees it
// (PCI_DMA_LIMIT_32BIT for a device with 32-bit address registers).
// Charged to the driver's own allocator.
WARN_UNUSED err_t pci_dma_alloc(struct pci_device *device, size_t size,
                                u64 addr_limit, struct pci_dma *out);

// Subscribing installs the kernel-side handler for the line, so it has
// to happen before anything device-side is unmasked. out_irq may be
// NULL.
WARN_UNUSED err_t pci_open_interrupt(struct pci_device *device, int *out_irq);

// MSI-X table entry `index`, written and unmasked, or with no MSI-X the
// function's one MSI message at index 0. A message is an edge: ack before
// draining, or what the device raises between the drain and the ack is
// lost. ERROR_OPERATION_NOT_SUPPORTED if the function has neither.
WARN_UNUSED err_t pci_open_msi(struct pci_device *device, u16 index,
                               int *out_irq);

// (Re-)registers the one-shot readiness watch, retrying until it
// lands. Call it again from on_irq before draining or acking, or the
// next interrupt has nothing listening.
void pci_irq_arm(struct pci_device *device, void (*on_irq)(int od));
void pci_irq_watch(int irq, void (*on_irq)(int od));

// EOIs the line once the device's own pending cause is cleared.
err_t pci_irq_ack(struct pci_device *device);

#endif // PCI_CLIENT_H
