// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <acpi/acpi_host.h>
#include <io.h>
#include <kmalloc.h>
#include <kprintf.h>
#include <lock.h>
#include <mmu.h>
#include <panic.h>
#include <pci.h>
#include <timer.h>
#include <uacpi/kernel_api.h>

static struct object *acpi_alloc;
static uacpi_phys_addr acpi_rsdp;

void acpi_host_init(struct object *alloc, uacpi_phys_addr rsdp) {
  acpi_alloc = alloc;
  acpi_rsdp = rsdp;
}

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out_rsdp_address) {
  *out_rsdp_address = acpi_rsdp;
  return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
  void *p = mmu_map_frames(addr, (addr & 0xFFF) + len,
                           MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT);
  return p ? p : UACPI_MAP_FAILED;
}

void uacpi_kernel_unmap(void *addr, uacpi_size len) {
  mmu_unmap_frames(addr, len, false);
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *msg) {
  (void)level;
  kprintf("[uACPI] %s", msg);
}

// The handle is the CONFIG_ADDRESS encoding, which is never zero.
#define PCI_HANDLE(bus, device, function)                                      \
  ((uacpi_handle)(uptr)(0x80000000u | ((u32)(bus) << 16) |                     \
                        ((u32)(device) << 11) | ((u32)(function) << 8)))
#define PCI_BUS(h) ((u8)((uptr)(h) >> 16))
#define PCI_DEVICE(h) ((u8)(((uptr)(h) >> 11) & 0x1F))
#define PCI_FUNCTION(h) ((u8)(((uptr)(h) >> 8) & 0x7))

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address,
                                          uacpi_handle *out_handle) {
  if (0 != address.segment || address.device > 31 || address.function > 7) {
    return UACPI_STATUS_UNIMPLEMENTED;
  }
  *out_handle = PCI_HANDLE(address.bus, address.device, address.function);
  return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle) {
  (void)handle;
}

static uacpi_status pci_read(uacpi_handle device, uacpi_size offset, u8 width,
                             u32 *value) {
  if (offset + width > 256) {
    return UACPI_STATUS_UNIMPLEMENTED;
  }
  *value = pci_config_read_at(PCI_BUS(device), PCI_DEVICE(device),
                              PCI_FUNCTION(device), (u16)offset, width);
  return UACPI_STATUS_OK;
}

static uacpi_status pci_write(uacpi_handle device, uacpi_size offset, u8 width,
                              u32 value) {
  if (offset + width > 256) {
    return UACPI_STATUS_UNIMPLEMENTED;
  }
  pci_config_write_at(PCI_BUS(device), PCI_DEVICE(device), PCI_FUNCTION(device),
                      (u16)offset, width, value);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read8(uacpi_handle device, uacpi_size offset,
                                    uacpi_u8 *value) {
  u32 v = 0;
  uacpi_status st = pci_read(device, offset, 1, &v);
  *value = (uacpi_u8)v;
  return st;
}

uacpi_status uacpi_kernel_pci_read16(uacpi_handle device, uacpi_size offset,
                                     uacpi_u16 *value) {
  u32 v = 0;
  uacpi_status st = pci_read(device, offset, 2, &v);
  *value = (uacpi_u16)v;
  return st;
}

uacpi_status uacpi_kernel_pci_read32(uacpi_handle device, uacpi_size offset,
                                     uacpi_u32 *value) {
  return pci_read(device, offset, 4, value);
}

uacpi_status uacpi_kernel_pci_write8(uacpi_handle device, uacpi_size offset,
                                     uacpi_u8 value) {
  return pci_write(device, offset, 1, value);
}

uacpi_status uacpi_kernel_pci_write16(uacpi_handle device, uacpi_size offset,
                                      uacpi_u16 value) {
  return pci_write(device, offset, 2, value);
}

uacpi_status uacpi_kernel_pci_write32(uacpi_handle device, uacpi_size offset,
                                      uacpi_u32 value) {
  return pci_write(device, offset, 4, value);
}

// The handle is the base port; uACPI bounds offsets by the mapped length.
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len,
                                 uacpi_handle *out_handle) {
  if (base + len > 0x10000) {
    return UACPI_STATUS_INVALID_ARGUMENT;
  }
  *out_handle = (uacpi_handle)(uptr)base;
  return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) {
  (void)handle;
}

#define IO_PORT(h, offset) ((u16)((uptr)(h) + (offset)))

uacpi_status uacpi_kernel_io_read8(uacpi_handle h, uacpi_size offset,
                                   uacpi_u8 *out_value) {
  *out_value = (uacpi_u8)inb(IO_PORT(h, offset));
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size offset,
                                    uacpi_u16 *out_value) {
  *out_value = inw(IO_PORT(h, offset));
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size offset,
                                    uacpi_u32 *out_value) {
  *out_value = inl(IO_PORT(h, offset));
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write8(uacpi_handle h, uacpi_size offset,
                                    uacpi_u8 in_value) {
  outb(IO_PORT(h, offset), in_value);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size offset,
                                     uacpi_u16 in_value) {
  outw(IO_PORT(h, offset), in_value);
  return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size offset,
                                     uacpi_u32 in_value) {
  outl(IO_PORT(h, offset), in_value);
  return UACPI_STATUS_OK;
}

void *uacpi_kernel_alloc(uacpi_size size) {
  return kmalloc_from(acpi_alloc, size);
}

void uacpi_kernel_free(void *mem) {
  kfree(mem);
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
  return timer_get_us() * 1000;
}

void uacpi_kernel_stall(uacpi_u8 usec) {
  u64 end = timer_get_us() + usec;
  while (timer_get_us() < end) {
  }
}

// uACPI only runs during boot, before the scheduler: there is nothing to
// yield to, so sleeps and waits spin.
void uacpi_kernel_sleep(uacpi_u64 msec) {
  u64 end = timer_get_ms() + msec;
  while (timer_get_ms() < end) {
  }
}

struct semaphore {
  u32 units;
};

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
  struct semaphore *s = kmalloc_from(acpi_alloc, sizeof(*s));
  if (s) {
    s->units = initial_units;
  }
  return s;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) {
  kfree(handle);
}

// Single-threaded: a semaphore with no units can only be signalled by AML
// running after this returns, so an infinite wait would never end.
uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle,
                                             uacpi_u16 timeout) {
  struct semaphore *s = handle;
  if (s->units) {
    s->units--;
    return UACPI_STATUS_OK;
  }
  if (0xFFFF == timeout) {
    kprintf("[uACPI] wait on an empty semaphore would never return\n");
    return UACPI_STATUS_TIMEOUT;
  }
  uacpi_kernel_sleep(timeout);
  return UACPI_STATUS_TIMEOUT;
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
  struct semaphore *s = handle;
  s->units++;
}

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
  return (uacpi_thread_id)1;
}

#define RFLAGS_IF (1 << 9)

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
  u64 flags;
  __asm__ volatile("pushfq\n\tpop %0\n\tcli" : "=r"(flags) : : "memory");
  return flags;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
  if (state & RFLAGS_IF) {
    __asm__ volatile("sti" : : : "memory");
  }
}

uacpi_handle uacpi_kernel_create_spinlock(void) {
  lock_t *lock = kmalloc_from(acpi_alloc, sizeof(*lock));
  if (lock) {
    lock_init(lock);
  }
  return (uacpi_handle)(uptr)lock;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) {
  kfree((void *)handle);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
  uacpi_cpu_flags flags = uacpi_kernel_disable_interrupts();
  lock_acquire((lock_t *)handle);
  return flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
  lock_release((lock_t *)handle);
  uacpi_kernel_restore_interrupts(flags);
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *req) {
  if (UACPI_FIRMWARE_REQUEST_TYPE_FATAL == req->type) {
    panic("ACPI: AML Fatal, type %x code %x arg %lx", (u32)req->fatal.type,
          req->fatal.code, (u64)req->fatal.arg);
  }
  kprintf("[uACPI] firmware request %d ignored\n", (int)req->type);
  return UACPI_STATUS_OK;
}

// No SCI is delivered: events are never enabled.
uacpi_status uacpi_kernel_install_interrupt_handler(
    uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle ctx,
    uacpi_handle *out_irq_handle) {
  (void)irq;
  (void)handler;
  (void)ctx;
  *out_irq_handle = (uacpi_handle)1;
  return UACPI_STATUS_OK;
}

uacpi_status
uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler,
                                         uacpi_handle irq_handle) {
  (void)handler;
  (void)irq_handle;
  return UACPI_STATUS_OK;
}

struct work_item {
  uacpi_work_handler handler;
  uacpi_handle ctx;
  bool queued;
  struct work_item *next;
};

static struct work_item *work_head;
static struct work_item **work_tail = &work_head;

uacpi_handle uacpi_kernel_create_work_item(void) {
  struct work_item *w = kmalloc_from(acpi_alloc, sizeof(*w));
  if (w) {
    w->queued = false;
  }
  return w;
}

void uacpi_kernel_free_work_item(uacpi_handle handle) {
  kfree(handle);
}

// Queued, not run here: uACPI schedules work while holding its own locks.
void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle work_item,
                                uacpi_work_handler handler, uacpi_handle ctx) {
  (void)type;
  struct work_item *w = work_item;
  w->handler = handler;
  w->ctx = ctx;
  if (w->queued) {
    return;
  }
  w->queued = true;
  w->next = NULL;
  *work_tail = w;
  work_tail = &w->next;
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
  while (work_head) {
    struct work_item *w = work_head;
    work_head = w->next;
    if (!work_head) {
      work_tail = &work_head;
    }
    w->queued = false;
    w->handler(w->ctx);
  }
  return UACPI_STATUS_OK;
}
