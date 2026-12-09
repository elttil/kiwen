// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/acpi.h>
#include <arch/amd64/apic.h>
#include <arch/amd64/gdt.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/msr.h>
#include <arch/amd64/regs.h>
#include <arch/amd64/smep.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/tlb.h>
#include <atomic.h>
#include <error.h>
#include <lock.h>
#include <log.h>
#include <mmu.h>
#include <panic.h>
#include <stddef.h>
#include <string.h>
#include <timer.h>
#include <typedefs.h>

#include <kprintf.h>

lock_t smp_lock;
lock_t smp_lock2;
volatile size_t current_items = 0;

// FIXME: Limited to 64 cores
struct kernel_thread kernel_threads[MAX_CORES];

_Static_assert(offsetof(struct kernel_thread, kernel_stack_top) == 0x10,
               "idt_asm.s PERCPU_KERNEL_STACK");
_Static_assert(offsetof(struct kernel_thread, user_rsp) == 0x18,
               "idt_asm.s PERCPU_USER_RSP");

void percpu_init(u8 apic_id) {
  struct kernel_thread *self = &kernel_threads[apic_id];
  self->core_id = apic_id;
  msr_set(MSR_GS_BASE, (u64)self);
  msr_set(MSR_KERNEL_GS_BASE, 0);
  smep_enable();
}

u8 *lapic_ptr = NULL;

static void mdelay(u64 s) {
  u64 start = timer_get_ms();
  for (; timer_get_ms() - start < s;)
    ;
}

static void udelay(u64 s) {
  u64 start = timer_get_us();
  for (; timer_get_us() - start < s;)
    ;
}

extern volatile u32 trampoline_cr3;
extern volatile u64 trampoline_stack_tops;

// One dedicated, never-shared region per core, indexed by real APIC id
// (the same value enable_core()'s `core` parameter is). Nothing after
// ap_stage3's initial `mov rsp` ever moves an AP's stack again, so this
// is not just the trampoline's stack but where that core's entire C
// execution lives - gdt_init/idt_init/task_new_core_init and the
// permanent task_legacy_switch() loop - and so has to be sized for
// ordinary kernel-mode execution, not a brief handoff.
#define AP_STACK_SIZE (32 * 1024)
static u8 ap_stacks[MAX_CORES][AP_STACK_SIZE] __attribute__((aligned(16)));

// The trampoline indexes this by its own CPUID initial APIC id, which is
// an 8-bit field - so it covers the whole id space rather than
// MAX_CORES, and an id that was never started reads 0 and faults at once
// instead of indexing past the end.
#define AP_STACK_TOP_SLOTS 256
static u64 ap_stack_tops[AP_STACK_TOP_SLOTS];

void wait_for_delivery(volatile u32 *);

u8 bspid_get(void) {
  struct cpuid_values values;
  cpuid(1, &values);
  return (u8)(values.ebx >> 24);
}

// Only pre-P6 Intel and pre-K8 AMD need 10ms between INIT and STARTUP, and
// 200us rather than 10us after each STARTUP.
static bool init_needs_delay(void) {
  struct cpuid_values v;
  cpuid(0, &v);
  bool intel = 0x756E6547 == v.ebx; // "Genu"
  bool amd = 0x68747541 == v.ebx;   // "Auth"
  cpuid(1, &v);
  u32 family = (v.eax >> 8) & 0xF;
  if (0xF == family) {
    family += (v.eax >> 20) & 0xFF;
  }
  return !((intel && 6 == family) || (amd && family >= 0xF));
}

void flush_tlb(void);
static void enable_core(int core) {

  u8 bspid = bspid_get(); // BSP id and spinlock flag
                          // get the BSP's Local APIC ID

  if (core < 0 || core >= MAX_CORES) {
    klog(LOG_ERROR,
         "APIC enable_core: APIC id %d out of range, not starting it\n", core);
    return;
  }

  u64 cr3 = get_cr3();
  // u64 cr3;
  //__asm__ __volatile__("mov %%cr3, %%rbx" : "=b"(cr3) : :);

  volatile u32 *ptr = (u32 *)((vaddr_t)&trampoline_cr3 + 0xFFFFFF8000000000);

  *ptr = (u32)cr3;

  // Each AP reads only its own slot, so filling one here cannot disturb
  // a core that is already starting.
  ap_stack_tops[core] = (vaddr_t)&ap_stacks[core][AP_STACK_SIZE];
  volatile u64 *tops_ptr =
      (u64 *)((vaddr_t)&trampoline_stack_tops + 0xFFFFFF8000000000);
  *tops_ptr = (vaddr_t)ap_stack_tops;

  int i = core;
  // do not start BSP, that's already running this code
  // #if 0
  if (core == bspid) { // FIXME: Incorrect
    return;
  }
#if 1
  lock_acquire(&smp_lock2);
#else
  lock_acquire(&smp_lock);
  current_items++;
  lock_release(&smp_lock);
#endif
  // #endif
  //   send INIT IPI

  // FIXME: Give correct names
  volatile u32 *apic_errors = (volatile u32 *)(lapic_ptr + 0x280);
  volatile u32 *apic_select = (volatile u32 *)(lapic_ptr + 0x310);
  volatile u32 *apic_trigger = (volatile u32 *)(lapic_ptr + 0x300);

  *apic_errors = 0;

  // Plain assignment, not OR: bits 24-31 are this register's whole
  // destination field, so OR-ing a new target onto what a previous
  // enable_core() left there only ever adds bits.
  *apic_select = (u32)i << 24;
  *apic_trigger = (*apic_trigger & 0xfff00000) | 0x00C500;

  wait_for_delivery(apic_trigger);

  *apic_select = (u32)i << 24;
  *apic_trigger = (*apic_trigger & 0xfff00000) | 0x008500;

  wait_for_delivery(apic_trigger);

  bool legacy = init_needs_delay();
  if (legacy) {
    mdelay(10);
  }
  // send STARTUP IPI (twice)
  for (int j = 0; j < 2; j++) {
    *apic_errors = 0;
    // Plain assignment, not OR: bits 24-31 are the whole destination
    // field, so OR-ing core 2 onto a leftover core 1 addresses APIC id 3.
    // apic_errors/apic_trigger are separate registers and keep their own
    // read-modify-write.
    *apic_select = (u32)i << 24;
    *apic_trigger = (*apic_trigger & 0xfff0f800) | 0x000608;

    udelay(legacy ? 200 : 10);
    wait_for_delivery(apic_trigger);
  }
}

void enable_core_asm(u64 rdi);

// volatile: a task can resume on another core between two calls
u8 core_id_get(void) {
  u64 id;
  __asm__ volatile("movq %%gs:%c1, %0"
                   : "=r"(id)
                   : "i"(offsetof(struct kernel_thread, core_id)));
  return (u8)id;
}

static volatile u32 cores_alive;

void smp_core_alive(void) {
  atomic_fetch_add_u32(&cores_alive, 1);
}

u32 smp_cores_alive(void) {
  return atomic_load_u32(&cores_alive);
}

void setup_syscall(void);
static void core_main(void) {
  gdt_init();
  idt_init();

  setup_syscall();
#if 1
  lock_release(&smp_lock2);
#else
  lock_acquire(&smp_lock);
  current_items--;
  lock_release(&smp_lock);
#endif

  __asm__("cli");

  for (; !get_task_head();) {
    __asm__("pause");
  }

  // Must happen before task_new_core_init() below: that performs a real,
  // one-way task switch and never returns, so anything after it here is
  // dead code for every AP. An AP that never arms its own periodic LAPIC
  // timer can never wake a task that hlts waiting for anything.
  // Asserted, not ignored: a false here leaves apic_virtual_base NULL, and
  // the first apic_register_write() past this point faults on NULL + reg
  // with nothing to say why.
  sa_assert_check(apic_enable());
  apic_timer_install();

  __asm__("cli");
  klog(LOG_SUCCESS, "New core initialized");
  tlb_core_online();
  smp_core_alive();
  task_new_core_init();

  u64 i = 0;
  for (;; i++) {
    __asm__("cli");
    task_legacy_switch();
  }
}

void ap_startup(void) {
  __asm__("cli");
  percpu_init(bspid_get());
  mmu_init_new_core();
  core_main();
  panic("core %d returned from core_main()", core_id_get());
}

void smp_init(struct multiboot_tag *tags) {
  struct MADT *madt;
  if (acpi_find_table(tags, "APIC", (void **)&madt)) {
    lapic_ptr = mmu_map_frames(madt->local_apic_address, 0x1000,
                               MMU_FLAG_PCD | MMU_FLAG_RW | MMU_FLAG_PRESENT);

    // One advance per entry, in the increment clause. Advancing inside the
    // if-block as well reads apic_processor_id out of the *following* MADT
    // record - a different entry type with a different layout and
    // record_length - and skips however many real entries the second
    // advance lands past.
    for (struct madt_entry *p = madt->entries;
         ((vaddr_t)p - (vaddr_t)madt) < madt->h.length && p->record_length >= 2;
         p = (struct madt_entry *)((vaddr_t)p + p->record_length)) {
      // Flags bit 0 is "enabled": firmware lists absent sockets too, and an
      // INIT/SIPI to an APIC id nobody has leaves smp_lock2 held forever.
      if (0 == p->entry_type && (p->local_apic.flags & 1)) {
        enable_core(p->local_apic.apic_id);
      }
    }
  }
#if 1
  lock_acquire(&smp_lock2);
#else
  lock_acquire(&smp_lock);
  current_items--;
  lock_release(&smp_lock);
#endif
}
