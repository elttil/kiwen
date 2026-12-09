// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <log.h>
#include <mount_table.h>
#include <string.h>
#include <sys/irq.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "pci_client.h"

#define LOG(fmt, ...) logmsg("libpci", fmt, ##__VA_ARGS__)

#define PAGE 4096u
#define CONFIG_COMMAND 0x04
#define CONFIG_STATUS 0x06
#define CONFIG_CAPABILITIES 0x34
#define STATUS_CAPABILITIES (1u << 4)
#define MAX_CAPABILITIES 48
#define CAP_MSIX 0x11
#define MSIX_TABLE 4
#define MSIX_BIR 7u
#define MSIX_ENTRY_SIZE 16
#define MSIX_VECTOR_MASKED 1u

err_t pci_open(struct pci_device *device, const char *path) {
  memset(device, 0, sizeof(*device));
  device->irq = -1;
  int od;
  const char *remainder;
  if (-1 == mount_table_resolve(path, &od, &remainder) || '\0' != *remainder) {
    return ERROR_NO_FILE;
  }
  device->od = od;
  return ERROR_SUCCESS;
}

err_t pci_describe(struct pci_device *device,
                   const struct pci_description **out) {
  if (!device->described) {
    TRY(sa_pci_describe(device->od, &device->description));
    device->described = true;
  }
  *out = &device->description;
  return ERROR_SUCCESS;
}

err_t pci_read8(struct pci_device *device, u8 offset, u8 *out) {
  u32 value;
  TRY(sa_pci_config_read(device->od, offset, 1, &value));
  *out = (u8)value;
  return ERROR_SUCCESS;
}

err_t pci_read16(struct pci_device *device, u8 offset, u16 *out) {
  u32 value;
  TRY(sa_pci_config_read(device->od, offset, 2, &value));
  *out = (u16)value;
  return ERROR_SUCCESS;
}

err_t pci_read32(struct pci_device *device, u8 offset, u32 *out) {
  return sa_pci_config_read(device->od, offset, 4, out);
}

err_t pci_command_set(struct pci_device *device, u16 set, u16 clear) {
  if ((set | clear) & ~PCI_COMMAND_ALLOWED) {
    return ERROR_PERMISSION_DENIED;
  }
  u16 command;
  TRY(pci_read16(device, CONFIG_COMMAND, &command));
  command = (u16)((command & ~clear) | set);
  return sa_pci_config_write(device->od, CONFIG_COMMAND, 2, command);
}

err_t pci_bar_size(struct pci_device *device, u8 index, u64 *out) {
  const struct pci_description *d;
  TRY(pci_describe(device, &d));
  if (index >= 6 || PCI_BAR_MEMORY != d->bars[index].type) {
    return ERROR_INVALID_ARGUMENT;
  }
  *out = d->bars[index].size;
  return ERROR_SUCCESS;
}

err_t pci_bar_subrange(struct pci_device *device, u8 index, size_t offset,
                       size_t length, int *out_od) {
  int od;
  TRY(sa_pci_open_bar(device->od, index, offset, length, PCI_CACHE_UNCACHED,
                      &od));
  *out_od = od;
  return ERROR_SUCCESS;
}

// The mapping keeps the object alive, so the od is not needed after.
err_t pci_map_bar_range(struct pci_device *device, u8 index, size_t offset,
                        size_t length, void **out) {
  int od;
  TRY(pci_bar_subrange(device, index, offset, length, &od));
  size_t mapped = (length + PAGE - 1) & ~(size_t)(PAGE - 1);
  err_t err =
      sa_mmap(NULL, mapped, PROT_READ | PROT_WRITE, MAP_SHARED, od, 0, out);
  close(od);
  return err;
}

err_t pci_map_bar(struct pci_device *device, u8 index, void **out) {
  if (index >= 6) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!device->bar[index]) {
    u64 size;
    TRY(pci_bar_size(device, index, &size));
    TRY(pci_map_bar_range(device, index, 0, size, &device->bar[index]));
  }
  *out = device->bar[index];
  return ERROR_SUCCESS;
}

err_t pci_unmap_bar(struct pci_device *device, u8 index) {
  if (index >= 6 || !device->bar[index]) {
    return ERROR_INVALID_ARGUMENT;
  }
  u64 size;
  TRY(pci_bar_size(device, index, &size));
  size_t mapped = (size + PAGE - 1) & ~(size_t)(PAGE - 1);
  TRY(sa_munmap(device->bar[index], mapped));
  device->bar[index] = NULL;
  return ERROR_SUCCESS;
}

err_t pci_open_ioport(struct pci_device *device, u8 index, int *out_ioport) {
  if (index >= 6) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (0 == device->ioport[index]) {
    const struct pci_description *d;
    TRY(pci_describe(device, &d));
    if (PCI_BAR_IO != d->bars[index].type) {
      return ERROR_INVALID_ARGUMENT;
    }
    TRY(sa_pci_open_bar(device->od, index, 0, d->bars[index].size,
                        PCI_CACHE_UNCACHED, &device->ioport[index]));
  }
  ASSIGN_PTR(out_ioport, device->ioport[index]);
  return ERROR_SUCCESS;
}

err_t pci_dma_alloc(struct pci_device *device, size_t size, u64 addr_limit,
                    struct pci_dma *out) {
  u64 device_addr;
  int od;
  void *virt;
  TRY(sa_pci_dma_alloc(device->od, size, addr_limit, &od, &virt, &device_addr));
  out->virt = virt;
  out->device_addr = device_addr;
  out->size = (size + PAGE - 1) & ~(u64)(PAGE - 1);
  out->od = od;
  return ERROR_SUCCESS;
}

err_t pci_open_interrupt(struct pci_device *device, int *out_irq) {
  if (-1 == device->irq) {
    int irq;
    TRY(sa_pci_open_irq(device->od, &irq));
    // Only once the line's handler exists may the device assert it.
    err_t err = pci_command_set(device, 0, PCI_COMMAND_INTERRUPT_DISABLE);
    if (ERROR_SUCCESS != err) {
      close(irq);
      return err;
    }
    device->irq = irq;
  }
  ASSIGN_PTR(out_irq, device->irq);
  return ERROR_SUCCESS;
}

static err_t find_capability(struct pci_device *device, u8 id, u8 *out) {
  u16 status;
  TRY(pci_read16(device, CONFIG_STATUS, &status));
  if (!(status & STATUS_CAPABILITIES)) {
    return ERROR_NO_FILE;
  }
  u8 cap;
  TRY(pci_read8(device, CONFIG_CAPABILITIES, &cap));
  for (int n = 0; n < MAX_CAPABILITIES && (cap & ~3) >= 0x40; n++) {
    cap &= ~3;
    u16 header;
    TRY(pci_read16(device, cap, &header));
    if (id == (header & 0xFF)) {
      *out = cap;
      return ERROR_SUCCESS;
    }
    cap = (u8)(header >> 8);
  }
  return ERROR_NO_FILE;
}

static err_t msix_write(struct pci_device *device, u8 cap, u16 index,
                        const struct pci_msi_message *message) {
  u32 table;
  TRY(pci_read32(device, cap + MSIX_TABLE, &table));
  u8 bar = table & MSIX_BIR;
  u64 offset = (u64)(table & ~MSIX_BIR) + (u64)index * MSIX_ENTRY_SIZE;
  u64 size;
  TRY(pci_bar_size(device, bar, &size));
  if (offset + MSIX_ENTRY_SIZE > size) {
    return ERROR_INVALID_ARGUMENT;
  }
  void *mapping;
  TRY(pci_map_bar(device, bar, &mapping));
  volatile u32 *entry = (volatile u32 *)((u8 *)mapping + offset);
  entry[0] = (u32)message->address;
  entry[1] = (u32)(message->address >> 32);
  entry[2] = message->data;
  entry[3] &= ~MSIX_VECTOR_MASKED;
  return ERROR_SUCCESS;
}

err_t pci_open_msi(struct pci_device *device, u16 index, int *out_irq) {
  int irq;
  struct pci_msi_message message;
  TRY(sa_pci_open_msi(device->od, index, &irq, &message));
  u8 cap;
  if (ERROR_SUCCESS == find_capability(device, CAP_MSIX, &cap)) {
    err_t e;
    if (ERROR_SUCCESS != (e = msix_write(device, cap, index, &message))) {
      close(irq);
      return e;
    }
  }
  *out_irq = irq;
  return ERROR_SUCCESS;
}

void pci_irq_watch(int irq, void (*on_irq)(int od)) {
  // Giving up here is invisible: nothing else ever re-arms an IRQ od,
  // so a dropped registration silently ends every future interrupt.
  while (!fs_server_watch_od(irq, on_irq)) {
    LOG("watch table full, retrying\n");
  }
}

void pci_irq_arm(struct pci_device *device, void (*on_irq)(int od)) {
  pci_irq_watch(device->irq, on_irq);
}

err_t pci_irq_ack(struct pci_device *device) {
  return sa_irq_ack(device->irq);
}
