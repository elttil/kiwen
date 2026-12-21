// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <atomic.h>
#include <dma.h>
#include <io.h>
#include <io_port.h>
#include <iommu.h>
#include <irq.h>
#include <lock.h>
#include <log.h>
#include <mmio.h>
#include <mmu.h>
#include <panic.h>
#include <pci.h>
#include <shm.h>
#include <string.h>
#include <sys/mman.h>
#include <syscalls.h>
#include <task.h>

#include <acpi/acpi_routing.h>
#include <arch/amd64/ioapic.h>
#include <arch/amd64/mptable.h>

#define CONFIG_ADDRESS 0xCF8
#define CONFIG_DATA 0xCFC
#define CONFIG_PORTS 8
#define CONFIG_SPACE 256

#define CONFIG_ID 0x00
#define CONFIG_COMMAND 0x04
#define CONFIG_STATUS 0x06
#define CONFIG_CLASS 0x08
#define CONFIG_HEADER_TYPE 0x0E
#define CONFIG_SECONDARY_BUS 0x19
#define CONFIG_BAR0 0x10
#define CONFIG_CAPABILITIES 0x34
#define CONFIG_INTERRUPT 0x3C
#define CONFIG_DEVICE_SPECIFIC 0x40

#define STATUS_CAPABILITIES (1u << 4)
#define VENDOR_NONE 0xFFFF
#define CLASS_BRIDGE 0x06
#define DECODE (PCI_COMMAND_IO_SPACE | PCI_COMMAND_MEMORY_SPACE)

#define CAP_POWER_MANAGEMENT 0x01
#define CAP_MSI 0x05
#define CAP_EXPRESS 0x10
#define CAP_ADVANCED_FEATURES 0x13
#define CAP_MSIX 0x11
#define CAP_ENHANCED_ALLOCATION 0x14
#define CAP_POWER_MANAGEMENT_LENGTH 8
#define CAP_EXPRESS_LENGTH 0x3C
#define CAP_ADVANCED_FEATURES_LENGTH 6
#define CAP_MSIX_LENGTH 12

#define MSI_CONTROL 2
#define MSI_ADDRESS 4
#define MSI_ADDRESS_HIGH 8
#define MSI_ENABLE (1u << 0)
#define MSI_MULTIPLE_ENABLE (7u << 4)
#define MSI_64BIT (1u << 7)
#define MSI_PER_VECTOR_MASK (1u << 8)
#define MSIX_TABLE_SIZE 0x7FFu
#define MSIX_FUNCTION_MASK (1u << 14)
#define MSIX_ENABLE (1u << 15)

#define MAX_FUNCTIONS 64
#define MAX_DENIED 8
#define MAX_CAPABILITIES 48
#define MAX_MSI_VECTORS 32

struct config_range {
  u16 start;
  u16 end;
};

struct pci_function {
  u8 bus, slot, func;
  struct pci_description description;
  u64 bar_address[6];
  // Another function's memory BAR lies in one of this BAR's pages, so
  // mapping it would hand that function's registers over too.
  bool bar_shares_page[6];
  u32 boot_bars[6];
  u16 boot_command;
  // What a PCI_WRITE_DEVICE write may not touch.
  struct config_range denied[MAX_DENIED];
  u8 num_denied;
  bool is_express;
  bool probed;
  // The live OBJECT_TYPE_PCI_FUNCTION, or NULL.
  struct object *holder;
  // The holder's, while its DMA is translated.
  struct iommu_domain *domain;
  // Capability offsets, 0 for none.
  u8 msi;
  u8 msix;
  u16 msix_entries;
  // Per MSI-X entry, or the one MSI message at 0: its vector, or 0. Held
  // until pci_function_close(), since the device may still be raising it.
  u8 msi_vectors[MAX_MSI_VECTORS];
};

static struct pci_function functions[MAX_FUNCTIONS];
static u64 num_functions;
// The CONFIG_ADDRESS/CONFIG_DATA pair is two accesses. Also guards every
// function's holder.
static lock_t pci_lock;

static bool config_ports_overlap(u16 port, u32 count) {
  return port < CONFIG_ADDRESS + CONFIG_PORTS &&
         CONFIG_ADDRESS < (u32)port + count;
}

static void config_select(const struct pci_function *f, u16 offset) {
  outl(CONFIG_ADDRESS, 0x80000000u | ((u32)f->bus << 16) |
                           ((u32)f->slot << 11) | ((u32)f->func << 8) |
                           (offset & 0xFCu));
}

// Narrow accesses use their own byte lanes: a dword read-modify-write would
// rewrite write-1-to-clear neighbours, and EHCI's byte-per-owner USBLEGSUP.
static u32 config_read(const struct pci_function *f, u16 offset, u8 width) {
  config_select(f, offset);
  u16 port = (u16)(CONFIG_DATA + (offset & 3));
  switch (width) {
  case 1:
    return (u8)inb(port);
  case 2:
    return inw(port);
  case 4:
    return inl(port);
  default:
    panic("PCI: config read of width %u", width);
  }
}

static void config_write(const struct pci_function *f, u16 offset, u8 width,
                         u32 value) {
  config_select(f, offset);
  u16 port = (u16)(CONFIG_DATA + (offset & 3));
  switch (width) {
  case 1:
    outb(port, (u8)value);
    break;
  case 2:
    outw(port, (u16)value);
    break;
  case 4:
    outl(port, value);
    break;
  default:
    panic("PCI: config write of width %u", width);
  }
}

// Devices hard-wire address bits they do not decode to 0 (the Ivy Bridge
// IGD's 63:39), so a BAR's size is its lowest writable bit, not ~mask + 1.
static u64 lowest_set_bit(u64 v) {
  return v & (~v + 1);
}

// Returns how many BAR slots this one takes: 2 for a 64-bit memory BAR.
static int size_bar(struct pci_function *f, int i) {
  struct pci_bar_info *bar = &f->description.bars[i];
  u16 offset = (u16)(CONFIG_BAR0 + i * 4);
  u32 lo = config_read(f, offset, 4);
  f->boot_bars[i] = lo;
  if (0 == lo) {
    return 1;
  }

  if (lo & 1) {
    config_write(f, offset, 4, 0xFFFFFFFF);
    u32 probe = config_read(f, offset, 4);
    config_write(f, offset, 4, lo);
    u64 base = lo & ~3u;
    u64 size = lowest_set_bit(probe & ~3u);
    if (0 == size || 0 == base) {
      return 1;
    }
    if (0 != base % size || base + size > 0x10000) {
      panic("PCI: %d:%d.%d BAR%d I/O %lx size %lx is misaligned or past 64K",
            f->bus, f->slot, f->func, i, base, size);
    }
    if (config_ports_overlap((u16)base, (u32)size)) {
      panic("PCI: %d:%d.%d BAR%d I/O %lx size %lx overlaps the config ports",
            f->bus, f->slot, f->func, i, base, size);
    }
    bar->type = PCI_BAR_IO;
    bar->size = size;
    f->bar_address[i] = base;
    return 1;
  }

  bool is_64 = 2 == ((lo >> 1) & 3);
  if (is_64 && i >= 5) {
    panic("PCI: %d:%d.%d BAR5 is a 64-bit BAR", f->bus, f->slot, f->func);
  }
  u32 hi = is_64 ? config_read(f, offset + 4, 4) : 0;
  if (is_64) {
    f->boot_bars[i + 1] = hi;
  }
  config_write(f, offset, 4, 0xFFFFFFFF);
  u32 probe_lo = config_read(f, offset, 4);
  u32 probe_hi = 0;
  if (is_64) {
    config_write(f, offset + 4, 4, 0xFFFFFFFF);
    probe_hi = config_read(f, offset + 4, 4);
    config_write(f, offset + 4, 4, hi);
  }
  config_write(f, offset, 4, lo);

  u64 base = ((u64)hi << 32) | (lo & ~0xFu);
  int slots = is_64 ? 2 : 1;
  u64 size = lowest_set_bit(((u64)probe_hi << 32) | (probe_lo & ~0xFu));
  if (0 == size || 0 == base) {
    return slots;
  }
  if (0 != base % size || base + size < base) {
    panic("PCI: %d:%d.%d BAR%d memory %lx size %lx is misaligned or wraps",
          f->bus, f->slot, f->func, i, base, size);
  }
  bar->type = PCI_BAR_MEMORY;
  bar->size = size;
  bar->flags = (u8)((is_64 ? PCI_BAR_64BIT : 0) |
                    ((lo & 0x8) ? PCI_BAR_PREFETCHABLE : 0));
  f->bar_address[i] = base;
  return slots;
}

static void size_bars(struct pci_function *f) {
  u16 command = (u16)config_read(f, CONFIG_COMMAND, 2);
  // Decode off while a BAR holds all ones, or the device answers there.
  config_write(f, CONFIG_COMMAND, 2, (u32)command & ~(u32)DECODE);
  for (int i = 0; i < 6;) {
    i += size_bar(f, i);
  }
  config_write(f, CONFIG_COMMAND, 2, command);
}

static void deny(struct pci_function *f, u16 start, u16 length) {
  u16 end =
      (u16)((start + length > CONFIG_SPACE) ? CONFIG_SPACE : start + length);
  if (f->num_denied < MAX_DENIED) {
    f->denied[f->num_denied++] = (struct config_range){start, end};
    return;
  }
  f->denied[0] = (struct config_range){CONFIG_DEVICE_SPECIFIC, CONFIG_SPACE};
}

static u16 enhanced_allocation_length(const struct pci_function *f, u16 cap) {
  u32 entries = (config_read(f, cap, 4) >> 16) & 0x3F;
  u16 length = 4;
  for (u32 i = 0; i < entries && cap + length < CONFIG_SPACE; i++) {
    u32 entry = config_read(f, (u16)(cap + length), 4);
    length = (u16)(length + 4 * (1 + (entry & 7)));
  }
  return length;
}

static u16 msi_data_offset(const struct pci_function *f) {
  u16 control = (u16)config_read(f, f->msi + MSI_CONTROL, 2);
  return (u16)(f->msi + ((control & MSI_64BIT) ? 0x0C : 0x08));
}

// Up to and including the pending bits, when there are per-vector masks.
static u16 msi_length(const struct pci_function *f) {
  u16 control = (u16)config_read(f, f->msi + MSI_CONTROL, 2);
  u16 end = (u16)(msi_data_offset(f) + 2);
  if (control & MSI_PER_VECTOR_MASK) {
    end = (u16)(msi_data_offset(f) + 12);
  }
  return (u16)(end - f->msi);
}

static void find_denied(struct pci_function *f) {
  if (!(config_read(f, CONFIG_STATUS, 2) & STATUS_CAPABILITIES)) {
    return;
  }
  u16 cap = config_read(f, CONFIG_CAPABILITIES, 1) & 0xFC;
  for (int n = 0; n < MAX_CAPABILITIES && cap >= CONFIG_DEVICE_SPECIFIC; n++) {
    switch (config_read(f, cap, 1)) {
    case CAP_POWER_MANAGEMENT:
      deny(f, cap, CAP_POWER_MANAGEMENT_LENGTH);
      break;
    case CAP_EXPRESS:
      f->is_express = true;
      deny(f, cap, CAP_EXPRESS_LENGTH);
      break;
    case CAP_ADVANCED_FEATURES:
      deny(f, cap, CAP_ADVANCED_FEATURES_LENGTH);
      break;
    case CAP_ENHANCED_ALLOCATION:
      deny(f, cap, enhanced_allocation_length(f, cap));
      break;
    case CAP_MSI:
      f->msi = (u8)cap;
      deny(f, cap, msi_length(f));
      break;
    case CAP_MSIX:
      f->msix = (u8)cap;
      f->msix_entries =
          (u16)((config_read(f, cap + MSI_CONTROL, 2) & MSIX_TABLE_SIZE) + 1);
      deny(f, cap, CAP_MSIX_LENGTH);
      break;
    default:
      break;
    }
    cap = config_read(f, cap + 1, 1) & 0xFC;
  }
}

static u64 page_down(u64 a) {
  return a & ~(u64)(PAGE_SIZE - 1);
}

static u64 page_up(u64 a) {
  return (a + PAGE_SIZE - 1) & ~(u64)(PAGE_SIZE - 1);
}

// Called with pci_lock held.
static void mark_shared_pages_for(struct pci_function *f) {
  for (int i = 0; i < 6; i++) {
    if (PCI_BAR_MEMORY != f->description.bars[i].type) {
      continue;
    }
    u64 x = f->bar_address[i];
    u64 x0 = page_down(x);
    u64 x1 = page_up(x + f->description.bars[i].size);
    bool subpage = f->description.bars[i].size < PAGE_SIZE;
    for (u64 b = 0; b < num_functions; b++) {
      struct pci_function *other = &functions[b];
      if (other == f || 0 != other->description.header_type) {
        continue;
      }
      if (other->probed) {
        for (int j = 0; j < 6; j++) {
          u64 y = other->bar_address[j];
          if (PCI_BAR_MEMORY == other->description.bars[j].type && y < x1 &&
              y + other->description.bars[j].size > x0) {
            f->bar_shares_page[i] = true;
            other->bar_shares_page[j] = true;
          }
        }
      } else if (subpage) {
        for (int j = 0; j < 6;) {
          u16 off = (u16)(CONFIG_BAR0 + j * 4);
          u32 lo = config_read(other, off, 4);
          if (0 == lo || (lo & 1)) {
            j++;
            continue;
          }
          bool is_64 = 2 == ((lo >> 1) & 3) && j < 5;
          u32 hi = is_64 ? config_read(other, (u16)(off + 4), 4) : 0;
          u64 y = ((u64)hi << 32) | (lo & ~0xFu);
          if (0 != y && y >= x0 && y < x1) {
            f->bar_shares_page[i] = true;
          }
          j += is_64 ? 2 : 1;
        }
      }
    }
  }
}

// Called with pci_lock held.
static void ensure_probed(struct pci_function *f) {
  if (f->probed) {
    return;
  }
  size_bars(f);
  find_denied(f);
  f->probed = true;
  mark_shared_pages_for(f);
}

static void find_buses(u8 bus, bool *present) {
  if (present[bus]) {
    return;
  }
  present[bus] = true;
  for (u8 slot = 0; slot < 32; slot++) {
    // Every function: a root port at function 1 or above has a bus too.
    for (u8 func = 0; func < 8; func++) {
      struct pci_function probe = {.bus = bus, .slot = slot, .func = func};
      if (VENDOR_NONE == (config_read(&probe, CONFIG_ID, 4) & 0xFFFF)) {
        if (0 == func) {
          break;
        }
        continue;
      }
      u8 header = (u8)config_read(&probe, CONFIG_HEADER_TYPE, 1);
      if (0 != (header & 0x7F)) {
        u8 secondary = (u8)config_read(&probe, CONFIG_SECONDARY_BUS, 1);
        if (0 != secondary) {
          find_buses(secondary, present);
        }
      }
      if (0 == func && 0 == (header & 0x80)) {
        break;
      }
    }
  }
}

static void add_function(struct pci_function probe, u32 id) {
  if (num_functions >= MAX_FUNCTIONS) {
    panic("PCI: more than %d functions, at %d:%d.%d", MAX_FUNCTIONS, probe.bus,
          probe.slot, probe.func);
  }
  struct pci_function *f = &functions[num_functions++];
  *f = probe;
  struct pci_description *d = &f->description;
  d->vendor = (u16)(id & 0xFFFF);
  d->device = (u16)(id >> 16);
  u32 class_info = config_read(f, CONFIG_CLASS, 4);
  d->class_code = (u8)(class_info >> 24);
  d->subclass = (u8)(class_info >> 16);
  d->prog_if = (u8)(class_info >> 8);
  d->revision = (u8)class_info;
  d->header_type = (u8)config_read(f, CONFIG_HEADER_TYPE, 1) & 0x7F;

  // Line 2 is the 8259 cascade and 0 the PIT.
  u8 line = (u8)config_read(f, CONFIG_INTERRUPT, 1);
  u8 pin = (u8)config_read(f, CONFIG_INTERRUPT + 1, 1);
  d->irq_pin = pin;
  d->irq_line =
      (0 != pin && line < 16 && 0 != line && 2 != line) ? line : PCI_IRQ_NONE;
  f->boot_command = (u16)config_read(f, CONFIG_COMMAND, 2);
}

void pci_scan(void) {
  static bool bus_present[256];
  find_buses(0, bus_present);
  for (int bus = 0; bus < 256; bus++) {
    if (!bus_present[bus]) {
      continue;
    }
    for (int slot = 0; slot < 32; slot++) {
      for (int func = 0; func < 8; func++) {
        struct pci_function probe = {
            .bus = (u8)bus, .slot = (u8)slot, .func = (u8)func};
        u32 id = config_read(&probe, CONFIG_ID, 4);
        if (VENDOR_NONE == (id & 0xFFFF)) {
          if (0 == func) {
            break;
          }
          continue;
        }
        add_function(probe, id);
        u8 header = (u8)config_read(&probe, CONFIG_HEADER_TYPE, 1);
        if (0 == func && 0 == (header & 0x80)) {
          break;
        }
      }
    }
  }
  klog(LOG_NOTE, "PCI: %d functions", (int)num_functions);
}

u32 pci_config_read_at(u8 bus, u8 slot, u8 func, u16 offset, u8 width) {
  struct pci_function f = {.bus = bus, .slot = slot, .func = func};
  lock_acquire(&pci_lock);
  u32 value = config_read(&f, offset, width);
  lock_release(&pci_lock);
  return value;
}

void pci_config_write_at(u8 bus, u8 slot, u8 func, u16 offset, u8 width,
                         u32 value) {
  struct pci_function f = {.bus = bus, .slot = slot, .func = func};
  lock_acquire(&pci_lock);
  config_write(&f, offset, width, value);
  lock_release(&pci_lock);
}

struct object *pci_bus_object_create(struct object *alloc) {
  return object_allocate(alloc, OBJECT_TYPE_PCI_BUS);
}

// A reset (D3hot to D0, FLR) can leave a BAR at its power-on value, and
// enabling decode then claims whatever range that names.
static void restore_bars(const struct pci_function *f) {
  for (int i = 0; i < 6; i++) {
    u16 offset = (u16)(CONFIG_BAR0 + i * 4);
    if (config_read(f, offset, 4) != f->boot_bars[i]) {
      config_write(f, offset, 4, f->boot_bars[i]);
    }
  }
}

static void command_write(const struct pci_function *f, u16 value) {
  u16 current = (u16)config_read(f, CONFIG_COMMAND, 2);
  if (f->probed && (value & ~current & DECODE)) {
    restore_bars(f);
  }
  config_write(f, CONFIG_COMMAND, 2, value);
}

static void msi_control_clear(const struct pci_function *f, u8 cap, u32 bits) {
  u16 control = (u16)config_read(f, cap + MSI_CONTROL, 2);
  config_write(f, cap + MSI_CONTROL, 2, control & ~bits);
}

static void msi_disable(const struct pci_function *f) {
  if (f->msix) {
    msi_control_clear(f, f->msix, MSIX_ENABLE | MSIX_FUNCTION_MASK);
  }
  if (f->msi) {
    msi_control_clear(f, f->msi, MSI_ENABLE | MSI_MULTIPLE_ENABLE);
  }
}

void pci_function_close(struct object *obj) {
  struct pci_function *f = obj->as.pci.function;
  if (!f) {
    return;
  }
  lock_acquire(&pci_lock);
  command_write(f, f->boot_command);
  msi_disable(f);
  for (u32 i = 0; i < MAX_MSI_VECTORS; i++) {
    if (f->msi_vectors[i]) {
      irq_msi_free(f->msi_vectors[i]);
      f->msi_vectors[i] = 0;
    }
  }
  lock_release(&pci_lock);
  if (f->domain) {
    iommu_detach(f->domain);
    f->domain = NULL;
  }
  lock_acquire(&pci_lock);
  f->holder = NULL;
  lock_release(&pci_lock);
}

static u8 devfn(const struct pci_function *f) {
  return (u8)(f->slot << 3 | f->func);
}

bool pci_dma_unmap(struct object *device, u64 address, u64 size) {
  struct iommu_domain *domain = device->as.pci.function->domain;
  if (!domain) {
    return false;
  }
  iommu_unmap(domain, address, size);
  return true;
}

static WARN_UNUSED err_t get_typed_od(int od, enum object_type type,
                                      struct object **out) {
  struct object *obj;
  GET_OD(od, &obj);
  if (type != obj->type) {
    return ERROR_INVALID_OD;
  }
  *out = obj;
  return ERROR_SUCCESS;
}

static WARN_UNUSED err_t install_or_release(struct object *alloc,
                                            struct object *obj, int *out_od) {
  err_t e;
  if (ERROR_SUCCESS != (e = task_od_install(alloc, obj, out_od))) {
    object_release(obj);
    return e;
  }
  return ERROR_SUCCESS;
}

static void hold_device(struct object *device, struct object **field) {
  atomic_fetch_add_u32(&device->references, 1);
  *field = device;
}

WARN_UNUSED err_t pci_sys_list(int bus_od, struct ubuf buf, u64 capacity,
                               struct ubuf out_total) {
  struct object *bus;
  TRY(get_typed_od(bus_od, OBJECT_TYPE_PCI_BUS, &bus));
  u64 count = capacity < num_functions ? capacity : num_functions;
  for (u64 i = 0; i < count; i++) {
    struct pci_listing l;
    memset(&l, 0, sizeof(l));
    l.bus = functions[i].bus;
    l.slot = functions[i].slot;
    l.func = functions[i].func;
    l.description = functions[i].description;
    struct ubuf slot;
    TRY(ubuf_element(buf, i, sizeof(l), &slot));
    TRY(copyout(slot, &l, sizeof(l)));
  }
  u64 total = num_functions;
  return UBUF_PUT(out_total, total);
}

WARN_UNUSED err_t pci_sys_open(int bus_od, u64 bus, u64 slot, u64 func,
                               struct ubuf out_od, int alloc_od) {
  struct object *bus_obj;
  TRY(get_typed_od(bus_od, OBJECT_TYPE_PCI_BUS, &bus_obj));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  struct pci_function *f = NULL;
  for (u64 i = 0; i < num_functions; i++) {
    if (functions[i].bus == bus && functions[i].slot == slot &&
        functions[i].func == func) {
      f = &functions[i];
    }
  }
  if (!f) {
    return ERROR_NO_FILE;
  }
  if (0 != f->description.header_type ||
      CLASS_BRIDGE == f->description.class_code) {
    return ERROR_PERMISSION_DENIED;
  }
  // Behind a conventional PCI bridge, requests carry the bridge's ID, so the
  // function cannot have a domain of its own.
  bool translated = iommu_translates(f->bus, devfn(f));
  if (translated && 0 != f->bus) {
    lock_acquire(&pci_lock);
    ensure_probed(f);
    bool is_express = f->is_express;
    lock_release(&pci_lock);
    if (!is_express) {
      return ERROR_PERMISSION_DENIED;
    }
  }

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_PCI_FUNCTION);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  obj->as.pci.write_level = PCI_WRITE_DEVICE;
  lock_acquire(&pci_lock);
  bool taken = NULL != f->holder;
  if (!taken) {
    f->holder = obj;
    obj->as.pci.function = f;
  }
  lock_release(&pci_lock);
  if (taken) {
    object_release(obj);
    return ERROR_PERMISSION_DENIED;
  }
  if (translated) {
    err_t err = iommu_attach(f->bus, devfn(f), alloc, &f->domain);
    if (ERROR_SUCCESS != err) {
      object_release(obj);
      return err;
    }
  }
  return task_od_publish(alloc, obj, out_od);
}

WARN_UNUSED err_t pci_sys_describe(int od, struct ubuf out) {
  struct object *obj;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &obj));
  struct pci_function *f = obj->as.pci.function;
  lock_acquire(&pci_lock);
  ensure_probed(f);
  struct pci_description desc = f->description;
  lock_release(&pci_lock);
  return UBUF_PUT(out, desc);
}

static WARN_UNUSED err_t check_access(u64 offset, u64 width) {
  if ((1 != width && 2 != width && 4 != width) || offset >= CONFIG_SPACE ||
      0 != offset % width) {
    return ERROR_INVALID_ARGUMENT;
  }
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t pci_sys_config_read(int od, u64 offset, u64 width,
                                      struct ubuf out) {
  struct object *obj;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &obj));
  TRY(check_access(offset, width));
  lock_acquire(&pci_lock);
  u32 value = config_read(obj->as.pci.function, (u16)offset, (u8)width);
  lock_release(&pci_lock);
  return UBUF_PUT(out, value);
}

static WARN_UNUSED err_t config_write_checked(const struct object *obj,
                                              u16 offset, u8 width, u32 value) {
  const struct pci_function *f = obj->as.pci.function;
  if (CONFIG_COMMAND == offset && 2 == width) {
    u16 current = (u16)config_read(f, CONFIG_COMMAND, 2);
    if ((value ^ current) & ~(u32)PCI_COMMAND_ALLOWED) {
      return ERROR_PERMISSION_DENIED;
    }
    command_write(f, (u16)value);
    return ERROR_SUCCESS;
  }
  if (PCI_WRITE_DEVICE != obj->as.pci.write_level ||
      offset < CONFIG_DEVICE_SPECIFIC) {
    return ERROR_PERMISSION_DENIED;
  }
  for (u8 i = 0; i < f->num_denied; i++) {
    if (offset < f->denied[i].end && f->denied[i].start < offset + width) {
      return ERROR_PERMISSION_DENIED;
    }
  }
  config_write(f, offset, width, value);
  return ERROR_SUCCESS;
}

WARN_UNUSED err_t pci_sys_config_write(int od, u64 offset, u64 width,
                                       u64 value) {
  struct object *obj;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &obj));
  TRY(check_access(offset, width));
  if (width < 4 && 0 != value >> (8 * width)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (value > 0xFFFFFFFFull) {
    return ERROR_INVALID_ARGUMENT;
  }
  lock_acquire(&pci_lock);
  ensure_probed(obj->as.pci.function);
  err_t err = config_write_checked(obj, (u16)offset, (u8)width, (u32)value);
  lock_release(&pci_lock);
  return err;
}

WARN_UNUSED err_t pci_sys_narrow(int od, u64 level) {
  struct object *obj;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &obj));
  if (PCI_WRITE_COMMAND != level && PCI_WRITE_DEVICE != level) {
    return ERROR_INVALID_ARGUMENT;
  }
  err_t err = ERROR_SUCCESS;
  lock_acquire(&pci_lock);
  if (level > obj->as.pci.write_level) {
    err = ERROR_PERMISSION_DENIED;
  } else {
    obj->as.pci.write_level = (u8)level;
  }
  lock_release(&pci_lock);
  return err;
}

WARN_UNUSED err_t pci_sys_open_bar(int od, u64 bar, u64 offset, u64 length,
                                   u64 cache, struct ubuf out_od,
                                   int alloc_od) {
  struct object *device;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &device));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  if (bar >= 6 || PCI_CACHE_UNCACHED != cache || 0 == length) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct pci_function *f = device->as.pci.function;
  lock_acquire(&pci_lock);
  ensure_probed(f);
  const struct pci_bar_info info = f->description.bars[bar];
  u64 address = f->bar_address[bar];
  bool shares_page = f->bar_shares_page[bar];
  lock_release(&pci_lock);

  if (PCI_BAR_MEMORY == info.type) {
    // Mapping from the page start would place the registers at an offset
    // the driver has no way to know.
    if (shares_page || 0 != address % PAGE_SIZE) {
      return ERROR_PERMISSION_DENIED;
    }
    u64 limit = page_up(info.size);
    if (0 != offset % PAGE_SIZE || offset >= limit || length > limit - offset) {
      return ERROR_INVALID_ARGUMENT;
    }
    struct object *obj;
    TRY(mmio_object_create(address + offset, page_up(length),
                           MMIO_CACHE_UNCACHED, alloc, &obj));
    hold_device(device, &obj->as.mmio.device);
    return task_od_publish(alloc, obj, out_od);
  }

  if (PCI_BAR_IO == info.type) {
    if (offset >= info.size || length > info.size - offset) {
      return ERROR_INVALID_ARGUMENT;
    }
    struct object *obj = io_port_range_object_create((u16)(address + offset),
                                                     (u16)length, alloc);
    if (!obj) {
      return ERROR_NO_MEMORY;
    }
    hold_device(device, &obj->as.io_port.device);
    return task_od_publish(alloc, obj, out_od);
  }
  return ERROR_INVALID_ARGUMENT;
}

struct irq_route {
  u8 ioapic_id;
  u8 ioapic_pin;
  bool active_low;
  bool level;
};

static struct pci_function *bridge_to(u8 secondary_bus) {
  for (u64 i = 0; i < num_functions; i++) {
    struct pci_function *f = &functions[i];
    if (1 != f->description.header_type) {
      continue;
    }
    if (secondary_bus == (u8)config_read(f, CONFIG_SECONDARY_BUS, 1)) {
      return f;
    }
  }
  return NULL;
}

// `pin` is config offset 0x3D as read: 1 is INTA.
static bool route_irq(u8 bus, u8 slot, u8 pin, struct irq_route *out) {
  struct acpi_irq_route acpi;
  if (acpi_pci_irq(bus, slot, pin, &acpi)) {
    out->active_low = acpi.active_low;
    out->level = acpi.level;
    return ioapic_from_gsi(acpi.gsi, &out->ioapic_id, &out->ioapic_pin);
  }
  struct mp_irq mp;
  if (mptable_pci_irq(bus, slot, pin, &mp)) {
    *out = (struct irq_route){mp.ioapic_id, mp.ioapic_pin, mp.active_low,
                              mp.level};
    return true;
  }
  if (0 == bus) {
    return false;
  }
  // Without a table entry of its own, a pin behind a bridge arrives on the
  // bridge's pin rotated by the device number.
  struct pci_function *bridge = bridge_to(bus);
  if (!bridge || bridge->bus >= bus) {
    return false;
  }
  return route_irq(bridge->bus, bridge->slot, (u8)((pin - 1 + slot) % 4 + 1),
                   out);
}

WARN_UNUSED err_t pci_sys_open_irq(int od, struct ubuf out_od, int alloc_od) {
  struct object *device;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &device));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  struct pci_function *f = device->as.pci.function;
  struct irq_route route;
  bool routed = false;
  lock_acquire(&pci_lock);
  if (0 != f->description.irq_pin) {
    routed = route_irq(f->bus, f->slot, f->description.irq_pin, &route);
  }
  lock_release(&pci_lock);
  if (!routed) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct object *obj;
  TRY(irq_subscribe(route.ioapic_id, route.ioapic_pin, route.active_low,
                    route.level, alloc, &obj));
  hold_device(device, &obj->as.irq.device);
  return task_od_publish(alloc, obj, out_od);
}

// MSI-X entries come up masked, so enabling the table raises nothing until
// the driver has written an entry and unmasked it.
static void msi_enable(const struct pci_function *f, u64 address, u32 data) {
  if (f->msix) {
    if (f->msi) {
      msi_control_clear(f, f->msi, MSI_ENABLE | MSI_MULTIPLE_ENABLE);
    }
    u16 control = (u16)config_read(f, f->msix + MSI_CONTROL, 2);
    config_write(f, f->msix + MSI_CONTROL, 2,
                 (control | MSIX_ENABLE) & ~MSIX_FUNCTION_MASK);
    return;
  }
  u16 control = (u16)config_read(f, f->msi + MSI_CONTROL, 2);
  config_write(f, f->msi + MSI_ADDRESS, 4, (u32)address);
  if (control & MSI_64BIT) {
    config_write(f, f->msi + MSI_ADDRESS_HIGH, 4, (u32)(address >> 32));
  }
  u16 data_offset = msi_data_offset(f);
  config_write(f, data_offset, 2, data);
  if (control & MSI_PER_VECTOR_MASK) {
    u32 mask = config_read(f, data_offset + 4, 4);
    config_write(f, data_offset + 4, 4, mask & ~1u);
  }
  config_write(f, f->msi + MSI_CONTROL, 2,
               (control & ~MSI_MULTIPLE_ENABLE) | MSI_ENABLE);
}

WARN_UNUSED err_t pci_sys_open_msi(int od, u64 index, struct ubuf out_od,
                                   struct ubuf out_message, int alloc_od) {
  struct object *device;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &device));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));

  struct pci_function *f = device->as.pci.function;
  struct pci_msi_message message = {0};
  lock_acquire(&pci_lock);
  ensure_probed(f);
  u64 limit = f->msix ? f->msix_entries : (f->msi ? 1 : 0);
  if (0 == limit) {
    lock_release(&pci_lock);
    return ERROR_OPERATION_NOT_SUPPORTED;
  }
  if (index >= limit || index >= MAX_MSI_VECTORS) {
    lock_release(&pci_lock);
    return ERROR_INVALID_ARGUMENT;
  }
  u8 vector = f->msi_vectors[index];
  if (0 == vector) {
    err_t err = irq_msi_allocate(&vector);
    if (ERROR_SUCCESS != err) {
      lock_release(&pci_lock);
      return err;
    }
    f->msi_vectors[index] = vector;
  }
  irq_msi_message(vector, &message.address, &message.data);
  msi_enable(f, message.address, message.data);
  lock_release(&pci_lock);

  struct object *obj;
  TRY(irq_msi_subscribe(vector, alloc, &obj));
  hold_device(device, &obj->as.irq.device);
  err_t err;
  if (ERROR_SUCCESS !=
      (err = copyout(out_message, &message, sizeof(message)))) {
    object_release(obj);
    return err;
  }
  return task_od_publish(alloc, obj, out_od);
}

WARN_UNUSED err_t pci_sys_dma_map(int od, int shm_od, u64 offset, u64 length,
                                  u64 addr_limit, struct ubuf out_od,
                                  struct ubuf out_addresses, u64 capacity,
                                  int alloc_od) {
  struct object *device;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &device));
  struct object *shm;
  TRY(get_typed_od(shm_od, OBJECT_TYPE_SHM, &shm));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  if (0 == length || 0 != offset % PAGE_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }
  u64 count;
  if (!mmu_frames_for_bytes(length, &count)) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (count > capacity) {
    return ERROR_INVALID_ARGUMENT;
  }
  // The frames first, then in place what the device calls each of them.
  u64 *addresses = kmalloc_from(alloc, count * sizeof(u64));
  if (!addresses) {
    return ERROR_NO_MEMORY;
  }
  err_t err;
  struct iommu_domain *domain = device->as.pci.function->domain;
  u64 device_address = 0;
  if (ERROR_SUCCESS !=
      (err = shm_frames(shm, offset / PAGE_SIZE, count, addresses))) {
    goto err_pci_sys_dma_map;
  }
  if (domain) {
    if (ERROR_SUCCESS !=
        (err = iommu_map_frames(domain, addresses, count, addr_limit, alloc,
                                &device_address))) {
      goto err_pci_sys_dma_map;
    }
    for (u64 i = 0; i < count; i++) {
      addresses[i] = device_address + i * PAGE_SIZE;
    }
  } else {
    for (u64 i = 0; i < count; i++) {
      if (addresses[i] + PAGE_SIZE - 1 > addr_limit) {
        err = ERROR_NO_MEMORY;
        goto err_pci_sys_dma_map;
      }
    }
  }

  struct object *obj = object_allocate(alloc, OBJECT_TYPE_DMA_MAP);
  if (!obj) {
    if (domain) {
      iommu_unmap(domain, device_address, count * PAGE_SIZE);
    }
    err = ERROR_NO_MEMORY;
    goto err_pci_sys_dma_map;
  }
  obj->as.dma_map.device_address = device_address;
  obj->as.dma_map.size = count * PAGE_SIZE;
  atomic_fetch_add_u32(&shm->references, 1);
  obj->as.dma_map.shm = shm;
  hold_device(device, &obj->as.dma_map.device);

  // From here on releasing `obj` undoes the mapping.
  err = copyout(out_addresses, addresses, count * sizeof(u64));
  kfree(addresses);
  if (ERROR_SUCCESS != err) {
    object_release(obj);
    return err;
  }
  int new_od;
  TRY(install_or_release(alloc, obj, &new_od));
  if (ERROR_SUCCESS != (err = UBUF_PUT(out_od, new_od))) {
    task_od_uninstall(new_od, obj);
    return err;
  }
  return ERROR_SUCCESS;
err_pci_sys_dma_map:
  kfree(addresses);
  return err;
}

WARN_UNUSED err_t pci_sys_dma_alloc(int od, u64 size, u64 addr_limit,
                                    struct ubuf out_od, struct ubuf out_cpu,
                                    struct ubuf out_device, int alloc_od) {
  struct object *device;
  TRY(get_typed_od(od, OBJECT_TYPE_PCI_FUNCTION, &device));
  struct object *alloc;
  TRY(task_alloc_resolve(alloc_od, &alloc));
  if (0 == size) {
    return ERROR_INVALID_ARGUMENT;
  }

  struct object *obj = dma_alloc(size, alloc);
  if (!obj) {
    return ERROR_NO_MEMORY;
  }
  struct iommu_domain *domain = device->as.pci.function->domain;
  u64 device_address = obj->as.dma.physical;
  if (domain) {
    err_t err = iommu_map(domain, device_address, obj->as.dma.size, addr_limit,
                          alloc, &device_address);
    if (ERROR_SUCCESS != err) {
      object_release(obj);
      return err;
    }
  } else if (device_address + obj->as.dma.size - 1 > addr_limit) {
    object_release(obj);
    return ERROR_NO_MEMORY;
  }
  obj->as.dma.device_address = device_address;
  hold_device(device, &obj->as.dma.device);

  int new_od;
  TRY(install_or_release(alloc, obj, &new_od));
  err_t err;
  if (ERROR_SUCCESS != (err = UBUF_PUT(out_od, new_od))) {
    task_od_uninstall(new_od, obj);
    return err;
  }
  if (ERROR_SUCCESS != (err = UBUF_PUT(out_device, device_address))) {
    task_od_uninstall(new_od, obj);
    return err;
  }
  // The mapping last: task_mmap() removes it again if out_cpu cannot be
  // written.
  if (ERROR_SUCCESS !=
      (err = task_mmap(NULL, obj->as.dma.size, PROT_READ | PROT_WRITE,
                       MAP_SHARED, (int)new_od, 0, out_cpu, alloc_od))) {
    task_od_uninstall(new_od, obj);
    return err;
  }
  return ERROR_SUCCESS;
}
