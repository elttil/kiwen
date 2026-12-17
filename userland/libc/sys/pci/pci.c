// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/mman.h>
#include <sys/pci.h>
#include <syscall.h>
#include <syscalls.h>

err_t sa_pci_list(int bus_od, struct pci_listing *buf, u64 capacity,
                  u64 *out_total) {
  return syscall(SYS_PCI_LIST, bus_od, (u64)buf, capacity, (u64)out_total, 0);
}

err_t sa_pci_open(int bus_od, u8 bus, u8 slot, u8 func, int *out_od) {
  return syscall_long(SYS_PCI_OPEN, bus_od, bus, slot, func, (u64)out_od,
                      sa_default_allocator(), 0, 0, 0, 0);
}

err_t sa_pci_describe(int od, struct pci_description *out) {
  return syscall(SYS_PCI_DESCRIBE, od, (u64)out, 0, 0, 0);
}

err_t sa_pci_config_read(int od, u16 offset, u8 width, u32 *out) {
  return syscall(SYS_PCI_CONFIG_READ, od, offset, width, (u64)out, 0);
}

err_t sa_pci_config_write(int od, u16 offset, u8 width, u32 value) {
  return syscall(SYS_PCI_CONFIG_WRITE, od, offset, width, value, 0);
}

err_t sa_pci_narrow(int od, enum pci_write_level level) {
  return syscall(SYS_PCI_NARROW, od, (u64)level, 0, 0, 0);
}

err_t sa_pci_open_bar(int od, u8 bar, u64 offset, u64 length,
                      enum pci_cache cache, int *out_od) {
  return syscall_long(SYS_PCI_OPEN_BAR, od, bar, offset, length, (u64)cache,
                      (u64)out_od, sa_default_allocator(), 0, 0, 0);
}

err_t sa_pci_open_irq(int od, int *out_od) {
  return syscall(SYS_PCI_OPEN_IRQ, od, (u64)out_od, sa_default_allocator(), 0,
                 0);
}

err_t sa_pci_open_msi(int od, u16 index, int *out_od,
                      struct pci_msi_message *out) {
  return syscall(SYS_PCI_OPEN_MSI, od, index, (u64)out_od, (u64)out,
                 sa_default_allocator());
}

err_t sa_pci_dma_map(int od, int shm, u64 offset, u64 length, u64 addr_limit,
                     int *out_od, u64 *out_addresses, u64 capacity) {
  return syscall_long(SYS_PCI_DMA_MAP, od, shm, offset, length, addr_limit,
                      (u64)out_od, (u64)out_addresses, capacity,
                      sa_default_allocator(), 0);
}

err_t sa_pci_dma_alloc(int od, u64 size, u64 addr_limit, int *out_od,
                       void **out_cpu, u64 *out_device) {
  return syscall_long(SYS_PCI_DMA_ALLOC, od, size, addr_limit, (u64)out_od,
                      (u64)out_cpu, (u64)out_device, sa_default_allocator(), 0,
                      0, 0);
}
