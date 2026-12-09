// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <csprng.h>
#include <drivers/framebuffer.h>
#include <drivers/serial.h>
#include <error.h>
#include <fcntl.h>
#include <hwrng.h>
#include <io_port.h>
#include <iommu.h>
#include <irq.h>
#include <kmalloc.h>
#include <kprintf.h>
#include <log.h>
#include <mmu.h>
#include <pci.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/kpoll.h>
#include <syscall.h>
#include <syscalls.h>
#include <task.h>
#include <timer.h>
#include <usage.h>

#include <acpi/acpi_routing.h>
#include <arch/amd64/apic.h>
#include <arch/amd64/gdt.h>
#include <arch/amd64/hpet.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/ioapic.h>
#include <arch/amd64/mptable.h>
#include <arch/amd64/msr.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/tlb.h>
#include <panic.h>

#include <crypto/SHA1/sha1.h>

#include "multiboot2.h"

struct multiboot_tag *tags;

// The init image, found among the multiboot modules by kmain2() and
// exec'd by init_task() below - which runs as a separate task, so
// these cannot be kmain2()'s own locals.
static void *initblob_address = NULL;
static size_t initblob_length = 0;
// What follows "initblob" on its module line, passed to init as argv[1..].
static struct sv initblob_cmdline;

#define PS2_DATA_PORT 0x60
#define PS2_STATUS_PORT 0x64
#define PS2_KEYBOARD_IRQ 1
#define PS2_MOUSE_IRQ 12

static WARN_UNUSED err_t mount_append(struct sb *mounts, const char *path,
                                      int od) {
  size_t start = mounts->length;
  int written = ksbprintf(mounts, "%s=%d", path, od);
  if (mounts->length - start != (size_t)written) {
    mounts->length = start;
    return ERROR_BUFFER_TOO_SMALL;
  }
  if (!sb_append_char(mounts, '\0')) {
    mounts->length = start;
    return ERROR_BUFFER_TOO_SMALL;
  }
  return ERROR_SUCCESS;
}

// Takes over the caller's reference, also on failure.
static WARN_UNUSED err_t mount_install(struct object *alloc, struct sb *mounts,
                                       const char *path, struct object *obj) {
  int od;
  err_t e;
  // 0-2 are init's stdio
  if (ERROR_SUCCESS != (e = task_od_install_offset(alloc, obj, 3, &od))) {
    object_release(obj);
    return e;
  }
  if (ERROR_SUCCESS != (e = mount_append(mounts, path, od))) {
    task_od_uninstall(od, obj);
  }
  return e;
}

static void init_mount(struct object *alloc, struct sb *mounts,
                       const char *path, struct object *obj) {
  err_t e;
  if (ERROR_SUCCESS != (e = mount_install(alloc, mounts, path, obj))) {
    panic("init mount %s failed: %s (%d)", path, error_name(e), e);
  }
}

static struct object *isa_irq_object_create(u8 isa_irq, struct object *alloc) {
  struct object *obj;
  err_t e;
  if (ERROR_SUCCESS != (e = irq_subscribe_isa(isa_irq, alloc, &obj))) {
    kprintf("ISA IRQ%u unavailable: %s (%d)\n", isa_irq, error_name(e), e);
    return NULL;
  }
  return obj;
}

// Every hardware capability there is, for init to hand on, named under
// "/hw/". A device the machine does not have is left out.
static void install_hardware(struct object *alloc, struct sb *mounts) {
  struct {
    const char *path;
    struct object *obj;
  } hardware[] = {
      {"/hw/pci", pci_bus_object_create(alloc)},
      {"/hw/cmos_key", io_port_object_create(0x70, 1, alloc)},
      {"/hw/cmos_value", io_port_object_create(0x71, 1, alloc)},
      {"/hw/ps2_data", io_port_object_create(PS2_DATA_PORT, 1, alloc)},
      {"/hw/ps2_status", io_port_object_create(PS2_STATUS_PORT, 1, alloc)},
      {"/hw/ps2_keyboard_irq", isa_irq_object_create(PS2_KEYBOARD_IRQ, alloc)},
      {"/hw/ps2_mouse_irq", isa_irq_object_create(PS2_MOUSE_IRQ, alloc)},
      {"/hw/framebuffer", framebuffer_object_create(alloc)},
  };
  for (size_t i = 0; i < sizeof(hardware) / sizeof(hardware[0]); i++) {
    if (hardware[i].obj) {
      init_mount(alloc, mounts, hardware[i].path, hardware[i].obj);
    }
  }
}

// pid 1, as its own kernel task rather than the child half of a
// fork(). Never returns: task_exec_mem() leaves for ring 3.
static void init_task(void *arg) {
  UNUSED(arg);
  int od;
  err_t err = task_serial_console(&od);
  if (ERROR_SUCCESS == err) {
    UNUSED(task_od_dup2(&kernel_allocator, od, 1));
    UNUSED(task_od_dup2(&kernel_allocator, od, 2));
    if (1 != od && 2 != od) {
      UNUSED(task_od_close(od));
    }
  }

  // Installed here rather than asked for, so there is no call that mints
  // authority out of nothing.
  struct object *root;
  err_t e;
  if (ERROR_SUCCESS != (e = alloc_root_object_create(&root))) {
    panic("init has no root allocator: %s (%d)", error_name(e), e);
  }

  // init carries what it needs to reach the disk inside its own ELF, so the
  // kernel's only job is getting init running. There is no path-based exec
  // fallback: the kernel has no filesystem of its own to resolve
  // "/bin/init" through, so a missing initblob is a boot configuration
  // error.
  sa_assert_check(initblob_address && "No embedded init blob found in the "
                                      "multiboot modules");
  // exec consumes args/envs, so both the array and the sv in it have to
  // be kfree-able - not a stack array holding a literal.
  u32 max_args = 1;
  for (size_t i = 0; i < initblob_cmdline.length; i++) {
    max_args += ' ' != initblob_cmdline.s[i] &&
                (0 == i || ' ' == initblob_cmdline.s[i - 1]);
  }
  struct sv *args = kcalloc_from(root, max_args, sizeof(struct sv));
  sa_assert_check(args);
  u32 num_args = 0;
  sa_assert_check(sv_clone_from(root, C_TO_SV("init"), &args[num_args++]));
  struct sv rest = initblob_cmdline;
  while (!sv_isempty(rest)) {
    struct sv word = sv_split_delim(rest, &rest, ' ');
    if (!sv_isempty(word)) {
      sa_assert_check(sv_clone_from(root, word, &args[num_args++]));
    }
  }

  // init's allocator from its first instruction, libc's setup included.
  static char init_mounts[8192];
  struct sb mounts_sb;
  sb_init_buffer(&mounts_sb, init_mounts, sizeof(init_mounts));
  init_mount(root, &mounts_sb, "/mem/self", root);

  struct {
    const char *path;
    struct object *obj;
  } required[] = {
      {"/sys/usage", usage_system_info_object_create(root)},
      {"/sys/adjtime", timer_adjtime_object_create(root)},
  };
  for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
    if (!required[i].obj) {
      panic("init has no %s", required[i].path);
    }
    init_mount(root, &mounts_sb, required[i].path, required[i].obj);
  }

  install_hardware(root, &mounts_sb);
  size_t mounts_length = mounts_sb.length;
  void *mounts = kmalloc_from(root, mounts_length);
  sa_assert_check(mounts);
  memcpy(mounts, init_mounts, mounts_length);
  e = task_exec_mem(initblob_address, initblob_length, args, num_args, NULL, 0,
                    mounts, mounts_length, root);
  panic("exec of init failed: %s (%d)", error_name(e), e);
}

static void kmain2(void) {
  kmalloc_init();

  for (struct multiboot_tag *tag = tags; tag->type != MULTIBOOT_TAG_TYPE_END;
       tag = (struct multiboot_tag *)((multiboot_uint8_t *)tag +
                                      ((tag->size + 7) & ~7u))) {
    if (MULTIBOOT_TAG_TYPE_FRAMEBUFFER == tag->type) {
      display_driver_init((struct multiboot_tag_framebuffer_common *)tag);
    }
  }
  interrupts_disable();
  log_enable_screen(false);
  klog(LOG_NOTE, "Log start");

  ioapic_init(tags, &kernel_allocator);
  bool have_mptable = mptable_init();

  klog(LOG_NOTE, "Trying to initialize time");
  timer_init(tags);

  klog(LOG_SUCCESS, "Timer Initialized");

  sa_assert_check(msr_is_available());

  klog(LOG_SUCCESS, "MSR Check complete");

  sa_assert_check(apic_enable());

  klog(LOG_SUCCESS, "Enabled APIC");

  // Before smp_init(), so every AP inherits the measurement instead of
  // racing to make its own - see apic_calibrate_timer().
  apic_calibrate_timer();

  for (struct multiboot_tag *tag = tags; tag->type != MULTIBOOT_TAG_TYPE_END;
       tag = (struct multiboot_tag *)((multiboot_uint8_t *)tag +
                                      ((tag->size + 7) & ~7u))) {
    if (MULTIBOOT_TAG_TYPE_MODULE == tag->type) {
      struct multiboot_tag_module *module = (struct multiboot_tag_module *)tag;
      size_t length = module->mod_end - module->mod_start;
      void *address = mmu_map_frames(module->mod_start, length,
                                     MMU_FLAG_RW | MMU_FLAG_PRESENT);
      if (!address) {
        panic("could not map multiboot module at %x", module->mod_start);
      }
      struct sv rest = C_TO_SV(module->cmdline);
      struct sv name = sv_split_delim(rest, &rest, ' ');
      // kexec puts the module's own path before its arguments
      if (!sv_isempty(name) && '/' == name.s[0]) {
        name = sv_split_delim(rest, &rest, ' ');
      }
      if (sv_eq(name, C_TO_SV("initblob"))) {
        initblob_address = address;
        initblob_length = length;
        if (!sv_isempty(rest)) {
          sa_assert_check(
              sv_clone_from(&kernel_allocator, rest, &initblob_cmdline));
        }
        klog(LOG_NOTE, "Init blob found");
      }
    }
  }

  interrupts_disable();

  smp_init(tags);
  klog(LOG_SUCCESS, "SMP Initialized");

  mmu_remove_identity();
  klog(LOG_SUCCESS, "MMU Identity mapping removed");

  sa_assert_check(task_init());
  klog(LOG_SUCCESS, "Scheduler Initialized");

  // There is no kernel-side filesystem of any kind. Device access is a
  // userland driver (ahcid, ps2d) holding a capability from "/hw/", so
  // there is nothing to register here.
  syscall_init();

  pci_scan();
  iommu_init(tags);
  if (!acpi_routing_init(tags, &kernel_allocator)) {
    if (!have_mptable) {
      panic("no PCI interrupt routing: neither ACPI _PRT nor an MP table");
    }
  }

  tlb_core_online();
  smp_core_alive();
  apic_timer_install();

  kprintf("Kernel star time until /init: %lums\n", timer_get_ms());

  log_disable_screen();

  sa_assert_check(ERROR_SUCCESS ==
                  task_spawn_kernel(&kernel_allocator, init_task, NULL, NULL));
  for (;;) {
    task_sleep(1000000000ULL);
    // The idle drain never runs while every core stays busy.
    serial_flush();
    iommu_poll_faults();
  }
}

// Entered from boot.s
void kmain(u32 magic, paddr_t arg, bool has_sse);
void kmain(u32 magic, paddr_t arg, bool has_sse) {
  // First, so every timestamp counts from kernel entry.
  timer_mark_boot();
  percpu_init(bspid_get());
  // Too early for panic(): no IDT and no APIC yet.
  if (MULTIBOOT2_BOOTLOADER_MAGIC != magic) {
    kprintf("Invalid multiboot magic: %x\n", magic);
    panic_halt_forever();
  }
  if (!has_sse) {
    kprintf("CPU does not support SSE\n");
    panic_halt_forever();
  }

  // TODO: without a HWRNG the CSPRNG is seeded from a zero key only
  if (!hwrng_init()) {
    klog(LOG_WARN, "HWRNG Failed to initalize");
  }
  csprng_init();

  if (!serial_init()) {
    klog(LOG_WARN, "serial loopback self-test failed");
  }

  gdt_init();

  // Before anything that can fault: without an IDT a fault or NMI triple-faults
  idt_init();

  sa_assert_check(mmu_init(arg));

  tags = (void *)(arg + 0xFFFFFF8000000000 + 8);
  mmu_update_stack(kmain2);
  // Don't do anything after this.
}
