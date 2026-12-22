// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/apic.h>
#include <arch/amd64/gdt.h>
#include <arch/amd64/idt.h>
#include <arch/amd64/ioapic.h>
#include <arch/amd64/smp.h>
#include <arch/amd64/tlb.h>
#include <csprng.h>
#include <io.h>
#include <kprintf.h>
#include <log.h>
#include <mmu.h>
#include <panic.h>
#include <stddef.h>
#include <string.h>
#include <syscalls.h>
#include <typedefs.h>
#include <ubuf.h>

#define MASTER_PIC_COMMAND_PORT 0x20
#define MASTER_PIC_DATA_PORT 0x21
#define SLAVE_PIC_COMMAND_PORT 0xA0
#define SLAVE_PIC_DATA_PORT 0xA1

#define ICW1_ICW4 0x01 /* ICW4 (not) needed */
#define ICW1_INIT 0x10 /* Initialization - required! */

#define ICW4_8086 0x01 /* 8086/88 (MCS-80/85) mode */

static inline void io_wait(void) {
  outb(0x80, 0);
}

static void pic_disable(void) {
  outb(MASTER_PIC_DATA_PORT, 0xff);
  outb(SLAVE_PIC_DATA_PORT, 0xff);
}

static void pic_remap(u8 offset) {
  unsigned char a1, a2;
  a1 = inb(MASTER_PIC_DATA_PORT);
  a2 = inb(SLAVE_PIC_DATA_PORT);

  outb(MASTER_PIC_COMMAND_PORT, ICW1_INIT | ICW1_ICW4);
  io_wait();
  outb(SLAVE_PIC_COMMAND_PORT, ICW1_INIT | ICW1_ICW4);
  io_wait();

  outb(MASTER_PIC_DATA_PORT, offset);
  io_wait();
  outb(SLAVE_PIC_DATA_PORT, (u8)(offset + 0x8));
  io_wait();

  outb(MASTER_PIC_DATA_PORT, 4);
  io_wait();
  outb(SLAVE_PIC_DATA_PORT, 2);
  io_wait();

  outb(MASTER_PIC_DATA_PORT, ICW4_8086);
  io_wait();
  outb(SLAVE_PIC_DATA_PORT, ICW4_8086);
  io_wait();

  outb(MASTER_PIC_DATA_PORT, a1);
  outb(SLAVE_PIC_DATA_PORT, a2);
}

static void pic_set_mask(u8 irq_line) {
  u16 port;
  u8 value;
  port = (irq_line < 8) ? MASTER_PIC_DATA_PORT : SLAVE_PIC_DATA_PORT;
  if (irq_line >= 8) {
    irq_line -= 8;
  }
  value = (u8)(inb(port) | (1 << irq_line));
  outb(port, value);
}

struct idtr {
  u16 limit;
  u64 base;
} __attribute__((packed));
_Static_assert(sizeof(struct idtr) == 10, "lidt operand");

struct interrupt_descriptor {
  u16 address_low;
  u16 selector;
  u8 ist;
  u8 flags;
  u16 address_mid;
  u32 address_high;
  u32 reserved;
} __attribute__((packed));
_Static_assert(sizeof(struct interrupt_descriptor) == 16, "64-bit IDT gate");

// The frame idt_asm.s builds: PUSH_REGS, the vector and error code, the CPU's
// iretq frame. FRAME_CS and FRAME_IST_PERCPU index it.
_Static_assert(offsetof(struct cpu_status, rax) == 0, "PUSH_REGS order");
_Static_assert(offsetof(struct cpu_status, r15) == 14 * 8, "PUSH_REGS order");
_Static_assert(offsetof(struct cpu_status, vector_number) == 15 * 8,
               "ISR stub push");
_Static_assert(offsetof(struct cpu_status, error_code) == 16 * 8,
               "ISR stub push");
_Static_assert(offsetof(struct cpu_status, iret_cs) == 15 * 8 + 3 * 8,
               "FRAME_CS");
_Static_assert(sizeof(struct cpu_status) == 15 * 8 + 7 * 8, "FRAME_IST_PERCPU");

struct interrupt_descriptor idt[256] __attribute__((aligned(0x1000)));

static void set_idt_entry(u8 vector, void (*handler)(void), u8 dpl) {
  u64 handler_addr = (u64)handler;

  struct interrupt_descriptor *entry = &idt[vector];
  entry->address_low = handler_addr & 0xFFFF;
  entry->address_mid = (handler_addr >> 16) & 0xFFFF;
  entry->address_high = (u32)(handler_addr >> 32);
  entry->selector = GDT_KERNEL_CODE_SELECTOR;
  entry->flags =
      (u8)(0xE /** 0b1110 */ | ((dpl & 0x3 /** 0b11 */) << 5) | (1 << 7));
  entry->ist = 0;
}

struct idtr idt_reg;

void asm_load_idt(void *address);
static void load_idt(void *idt_addr) {
  idt_reg.limit = 0xFFF;
  idt_reg.base = (u64)idt_addr;
  asm_load_idt(&idt_reg);
}

// Without a handler a double fault is a triple fault: a CPU reset.
static void double_fault(struct cpu_status *r) {
  panic("double fault at ip %lx, error code %lx", r->iret_rip, r->error_code);
}

void interrupt_stub(void);

void (*isr_list[])(void) = {
    isr0,   isr1,   isr2,   isr3,   isr4,   isr5,   isr6,   isr7,   isr8,
    isr9,   isr10,  isr11,  isr12,  isr13,  isr14,  isr15,  isr16,  isr17,
    isr18,  isr19,  isr20,  isr21,  isr22,  isr23,  isr24,  isr25,  isr26,
    isr27,  isr28,  isr29,  isr30,  isr31,  isr32,  isr33,  isr34,  isr35,
    isr36,  isr37,  isr38,  isr39,  isr40,  isr41,  isr42,  isr43,  isr44,
    isr45,  isr46,  isr47,  isr48,  isr49,  isr50,  isr51,  isr52,  isr53,
    isr54,  isr55,  isr56,  isr57,  isr58,  isr59,  isr60,  isr61,  isr62,
    isr63,  isr64,  isr65,  isr66,  isr67,  isr68,  isr69,  isr70,  isr71,
    isr72,  isr73,  isr74,  isr75,  isr76,  isr77,  isr78,  isr79,  isr80,
    isr81,  isr82,  isr83,  isr84,  isr85,  isr86,  isr87,  isr88,  isr89,
    isr90,  isr91,  isr92,  isr93,  isr94,  isr95,  isr96,  isr97,  isr98,
    isr99,  isr100, isr101, isr102, isr103, isr104, isr105, isr106, isr107,
    isr108, isr109, isr110, isr111, isr112, isr113, isr114, isr115, isr116,
    isr117, isr118, isr119, isr120, isr121, isr122, isr123, isr124, isr125,
    isr126, isr127, isr128, isr129, isr130, isr131, isr132, isr133, isr134,
    isr135, isr136, isr137, isr138, isr139, isr140, isr141, isr142, isr143,
    isr144, isr145, isr146, isr147, isr148, isr149, isr150, isr151, isr152,
    isr153, isr154, isr155, isr156, isr157, isr158, isr159, isr160, isr161,
    isr162, isr163, isr164, isr165, isr166, isr167, isr168, isr169, isr170,
    isr171, isr172, isr173, isr174, isr175, isr176, isr177, isr178, isr179,
    isr180, isr181, isr182, isr183, isr184, isr185, isr186, isr187, isr188,
    isr189, isr190, isr191, isr192, isr193, isr194, isr195, isr196, isr197,
    isr198, isr199, isr200, isr201, isr202, isr203, isr204, isr205, isr206,
    isr207, isr208, isr209, isr210, isr211, isr212, isr213, isr214, isr215,
    isr216, isr217, isr218, isr219, isr220, isr221, isr222, isr223, isr224,
    isr225, isr226, isr227, isr228, isr229, isr230, isr231, isr232, isr233,
    isr234, isr235, isr236, isr237, isr238, isr239, isr240, isr241, isr242,
    isr243, isr244, isr245, isr246, isr247, isr248, isr249, isr250, isr251,
    isr252, isr253, isr254, isr255,
};

interrupt_handler list_of_handlers[256];

void interrupt_dispatch(struct cpu_status *r) {
  // NMI is exempt: it is the panic's own core-stop.
  if (panic_in_progress() && 0x02 != r->vector_number) {
    panic_halt_forever();
  }

  tlb_interrupt_enter();

  const interrupt_handler handler = list_of_handlers[r->vector_number];
  if (NULL == handler) {
    // TODO: panic for an exception vector such as #MC; this iretqs past it
    kprintf("[NOTE] Interrupt(0x%lx) called but has no interrupt handler\n",
            r->vector_number);
    if (r->vector_number >= 0x20) {
      apic_eoi();
    }
    return;
  }

  if (r->vector_number >= 0x20) {
    // Both IPIs follow what a task can cause, so they earn no entropy
    // credit.
    csprng_add_interrupt_entropy(r->vector_number, r->iret_rip,
                                 APIC_VECTOR_RESCHEDULE != r->vector_number &&
                                     APIC_VECTOR_TLB_SHOOTDOWN !=
                                         r->vector_number);
  }

  handler(r);

  // Not in kernel mode, where the task may hold locks; not for exceptions,
  // whose handlers deliver their own signal.
  if (GDT_KERNEL_CODE_SELECTOR != r->iret_cs && r->vector_number >= 0x20) {
    task_take_kill_request();
    task_take_signal_interrupt(r);
  }
}

struct stackframe {
  struct stackframe *rbp;
  u64 rip;
};

lock_t lock_fault;

void *get_current_sbp(void);
void dump_backtrace(u32 max_frames) {
  struct stackframe *stk = (void *)get_current_sbp();
  kprintf("Stack trace:\n");
  for (u32 frame = 0; stk && frame < max_frames; ++frame) {
    if (!mmu_kernel_pointer_mapped(stk, sizeof(*stk))) {
      kprintf("(backtrace stopped: %p not mapped)\n", (void *)stk);
      break;
    }
    if (stk->rip >= KERNEL_VIRTUAL_BASE) {
      kprintf("addr2line -e kernel/salsola.elf 0x%lx\n", stk->rip);
    } else {
      if (get_current_task()) {
        kprintf("addr2line -e sysroot/bin/" SV_FMT " 0x%lx\n",
                SV_FMT_ARG(get_current_task()->process->program_name),
                stk->rip);
      } else {
        kprintf("addr2line -e unknown 0x%lx\n", stk->rip);
      }
    }
    stk = stk->rbp;
  }
}

// copyin() holds the user lock across the copy, so a sibling thread cannot
// unmap `src` part way.
static bool user_read(void *dst, const void *src, u64 length) {
  struct ubuf from;
  if (ERROR_SUCCESS != ubuf_user((u64)src, length, &from)) {
    return false;
  }
  if (ERROR_SUCCESS != copyin(dst, from, length)) {
    return false;
  }
  return true;
}

// Memory the faulting code named, such as its instructions. Only after
// fault_begin().
static bool fault_read(const struct cpu_status *r, void *dst, const void *src,
                       u64 length) {
  if (GDT_KERNEL_CODE_SELECTOR != r->iret_cs) {
    return user_read(dst, src, length);
  }
  // fault_begin() has stopped every other core: nothing unmaps `src` between
  // the check and the copy.
  if (!mmu_kernel_pointer_mapped(src, length)) {
    return false;
  }
  memcpy(dst, src, length);
  return true;
}

static bool exception_signal(u64 vector, u64 *out) {
  switch (vector) {
  case 1: // #DB, single-step or a debug register
  case 3: // #BP, int3
    *out = SIGNAL_TRAP;
    return true;
  case 4:  // #OF
  case 5:  // #BR
  case 10: // #TS
  case 11: // #NP
  case 12: // #SS
  case 13: // #GP
  case 14: // #PF
  case 17: // #AC
    *out = SIGNAL_SEGV;
    return true;
  case 0:  // #DE
  case 7:  // #NM
  case 16: // #MF
  case 19: // #XM
    *out = SIGNAL_FPE;
    return true;
  case 6: // #UD
    *out = SIGNAL_ILL;
    return true;
  default:
    return false;
  }
}

static void fault_begin(struct cpu_status *r) {
  if (GDT_KERNEL_CODE_SELECTOR == r->iret_cs) {
    panic_begin();
    log_enable_screen(true);
  }
  lock_acquire(&lock_fault);
}

static void fault_finish(struct cpu_status *r) {
  bool is_kernel = (GDT_KERNEL_CODE_SELECTOR == r->iret_cs);
  lock_release(&lock_fault);
  if (is_kernel) {
    panic("exception %lx in kernel mode at ip %lx, error code %lx",
          r->vector_number, r->iret_rip, r->error_code);
  }
  u64 signo;
  u8 code = 1;
  if (exception_signal(r->vector_number, &signo)) {
    code = (u8)(128 + signo);
  }

  // task_exit() assumes interrupts are already masked
  __asm__("cli");
  task_exit(code);
}

static void page_fault(struct cpu_status *r) {
  // Read once: a fault taken while handling this one overwrites CR2
  u64 cr2 = cr2_get();
  bool from_user = (GDT_KERNEL_CODE_SELECTOR != r->iret_cs);
  // Ring 0 never resolves a fault on user memory: copyout() backs the page
  // and refreshes its translation (if warranted) before the write.
  if (from_user &&
      (mmu_check_fake_allocation((void *)cr2) ||
       mmu_fault_was_stale_permission((void *)cr2, r->error_code))) {
    return;
  }

  if (from_user) {
    if (task_deliver_fault(r, SIGNAL_SEGV, cr2)) {
      return;
    }
  }

  fault_begin(r);
  kprintf("Page Fault\n");
  kprintf("CR2: %lx\n", cr2);
  struct mmu_guardpage_info guard;
  if (mmu_guardpage_lookup((void *)cr2, &guard)) {
    if (guard.start) {
      kprintf("Guard page: %lu bytes %s a %lu byte region at %p\n",
              (unsigned long)guard.distance,
              guard.trailing ? "past the end of" : "before the start of",
              (unsigned long)guard.size, guard.start);
    } else {
      kprintf("Guard page, with no mapped region beside it\n");
    }
  } else if (mmu_page_is_stale((void *)cr2)) {
    kprintf("Unmapped kernel page: use after free\n");
  }
  if (get_current_task()) {
    kprintf("Program: " SV_FMT "\n",
            SV_FMT_ARG(get_current_task()->process->program_name));
  }
  kprintf("IP: %lx\n", r->iret_rip);
  bool present = (r->error_code & (1 << 0)) ? 1 : 0;
  bool write = (r->error_code & (1 << 1)) ? 1 : 0;
  bool user = (r->error_code & (1 << 2)) ? 1 : 0;
  bool reserved = (r->error_code & (1 << 3)) ? 1 : 0;
  bool instruction_fetch = (r->error_code & (1 << 4)) ? 1 : 0;
  bool protection_key = (r->error_code & (1 << 5)) ? 1 : 0;
  kprintf("present: %d\n", present);
  kprintf("write: %d\n", write);
  kprintf("user: %d\n", user);
  kprintf("reserved: %d\n", reserved);
  kprintf("instruction_fetch: %d\n", instruction_fetch);
  kprintf("protection_key: %d\n", protection_key);
  kprintf("rsp: %lx\n", r->iret_rsp);

  kprintf("Instructions at IP(%lx):\n", r->iret_rip);
  u8 code[0x20];
  if (fault_read(r, code, (const void *)r->iret_rip, sizeof(code))) {
    for (size_t i = 0; i < sizeof(code); i++) {
      kprintf("%02x ", code[i]);
    }
    kprintf("\n");
  } else {
    kprintf("(not mapped)\n");
  }

  kprintf("CR3: %lx\n", mmu_get_active_directory()->physical);

  for (int i = 0; i < MAX_CORES; i++) {
    struct mmu_directory *d = kernel_threads[i].active_directory;
    if (d) {
      kprintf("core%d active_directory=%p physical=%lx\n", i, (void *)d,
              d->physical);
    }
  }

  task_debug_dump_cores();

  dump_backtrace(300);

  fault_finish(r);
}

static void opcode_fault(struct cpu_status *r) {
  if (GDT_KERNEL_CODE_SELECTOR != r->iret_cs) {
    if (task_deliver_fault(r, SIGNAL_ILL, r->iret_rip)) {
      return;
    }
  }

  fault_begin(r);
  kprintf("Invalid opcode\n");
  kprintf("Processor: %d\n", core_id_get());
  kprintf("IP: %lx\n", r->iret_rip);
  struct task *task = get_current_task();
  if (task) {
    kprintf("Process: " SV_FMT "\n", SV_FMT_ARG(task->process->program_name));
  }
  kprintf("Instructions(10): \n");
  u8 code[10];
  if (fault_read(r, code, (const void *)r->iret_rip, sizeof(code))) {
    for (size_t i = 0; i < sizeof(code); i++) {
      kprintf("0x%02x ", code[i]);
    }
  } else {
    kprintf("(not mapped)");
  }
  kprintf("\n");
  kprintf("\n");
  dump_backtrace(300);
  fault_finish(r);
}

static void div_fault(struct cpu_status *r) {
  if (GDT_KERNEL_CODE_SELECTOR != r->iret_cs) {
    if (task_deliver_fault(r, SIGNAL_FPE, r->iret_rip)) {
      return;
    }
  }

  fault_begin(r);
  kprintf("Division by zero\n");
  kprintf("Processor: %d\n", core_id_get());
  kprintf("IP: %lx\n", r->iret_rip);
  kprintf("CS: %lx\n", r->iret_cs);
  kprintf("SS: %lx\n", r->iret_ss);
  kprintf("RSP: %lx\n", r->iret_rsp);
  kprintf("Error code: %lx\n", r->error_code);
  struct task *task = get_current_task();
  if (task) {
    kprintf("Process: " SV_FMT "\n", SV_FMT_ARG(task->process->program_name));
  } else {
    kprintf("No task\n");
  }
  dump_backtrace(300);
  fault_finish(r);
}

static void ac_fault(struct cpu_status *r) {
  fault_begin(r);
  kprintf("Alignment Check\n");
  kprintf("Processor: %d\n", core_id_get());
  kprintf("IP: %lx\n", r->iret_rip);
  kprintf("CS: %lx\n", r->iret_cs);
  kprintf("SS: %lx\n", r->iret_ss);
  kprintf("RSP: %lx\n", r->iret_rsp);
  kprintf("Error code: %lx\n", r->error_code);
  struct task *task = get_current_task();
  if (task) {
    kprintf("Process: " SV_FMT "\n", SV_FMT_ARG(task->process->program_name));
  } else {
    kprintf("No task\n");
  }
  dump_backtrace(300);
  fault_finish(r);
}

static void gpt_fault(struct cpu_status *r) {
  // Error code bit 0: an external event reached a missing gate, not the
  // task's doing.
  bool external = r->error_code & 1;
  if (!external && GDT_KERNEL_CODE_SELECTOR != r->iret_cs) {
    if (task_deliver_fault(r, SIGNAL_SEGV, r->iret_rip)) {
      return;
    }
  }

  fault_begin(r);
  kprintf("General Protection Fault\n");
  kprintf("Processor: %d\n", core_id_get());
  kprintf("Vec: %lx\n", r->vector_number);
  kprintf("IP: %lx\n", r->iret_rip);
  kprintf("CS: %lx\n", r->iret_cs);
  kprintf("SS: %lx\n", r->iret_ss);
  kprintf("RSP: %lx\n", r->iret_rsp);
  kprintf("Error code: %lx\n", r->error_code);

  kprintf("r12: %lx\n", r->r12);
  kprintf("rax: %lx\n", r->rax);

  u8 e = r->error_code & 0x1;
  u8 tbl = (r->error_code >> 1) & 0x3;
  u16 index = (r->error_code >> 3) & 0x1fff;
  kprintf("e: 0x%x\n", e);
  kprintf("tbl: 0x%x\n", tbl);
  kprintf("index: 0x%x\n", index);

  if (e) {
    // TODO: from kernel mode fault_begin() has already stopped every other
    // core, so returning here leaves the machine wedged
    apic_eoi();
    if (GDT_KERNEL_CODE_SELECTOR == r->iret_cs) {
      log_disable_screen();
    }
    lock_release(&lock_fault);
    return;
  }

  struct task *task = get_current_task();
  if (task) {
    kprintf("Process: " SV_FMT "\n", SV_FMT_ARG(task->process->program_name));
  } else {
    kprintf("No task\n");
  }
  dump_backtrace(300);
  fault_finish(r);
}

// No lock or kprintf once a panic runs: the panicking core may hold them.
static void nmi_fault(struct cpu_status *r) {
  if (!panic_in_progress()) {
    kprintf("[NOTE] NMI on core %d, ip %lx - ignored\n", core_id_get(),
            r->iret_rip);
    return;
  }
  panic_acknowledge_stop();
  panic_halt_forever();
}

static void exception_fault(struct cpu_status *r) {
  u64 signo;
  if (exception_signal(r->vector_number, &signo)) {
    if (GDT_KERNEL_CODE_SELECTOR != r->iret_cs) {
      if (task_deliver_fault(r, signo, r->iret_rip)) {
        return;
      }
    }
  }

  fault_begin(r);
  kprintf("Exception %lx\n", r->vector_number);
  kprintf("Processor: %d\n", core_id_get());
  kprintf("IP: %lx\n", r->iret_rip);
  kprintf("CS: %lx\n", r->iret_cs);
  kprintf("RSP: %lx\n", r->iret_rsp);
  kprintf("Error code: %lx\n", r->error_code);
  struct task *task = get_current_task();
  if (task) {
    kprintf("Process: " SV_FMT "\n", SV_FMT_ARG(task->process->program_name));
  } else {
    kprintf("No task\n");
  }
  dump_backtrace(300);
  fault_finish(r);
}

void handler_install(u8 num, interrupt_handler handler, u8 dpl) {
  set_idt_entry(num, isr_list[num], dpl);
  list_of_handlers[num] = handler;
}

interrupt_handler handler_get(u8 num) {
  return list_of_handlers[num];
}

bool idt_has_init = false;

bool has_disabled_pic = false;

void idt_init(void) {
  if (!has_disabled_pic) {
    pic_remap(0x20);
    for (u8 i = 0; i < 0x10; i++) {
      pic_set_mask(i);
    }
    pic_disable();

    has_disabled_pic = true;
  }

  if (!idt_has_init) {
    lock_init(&lock_fault);
    memset(list_of_handlers, 0, sizeof(void *) * 256);

    handler_install(0x00, div_fault, 0);
    handler_install(0x0E, page_fault, 0);
    handler_install(0x0D, gpt_fault, 0);
    handler_install(0x06, opcode_fault, 0);
    handler_install(0x11, ac_fault, 0);
    handler_install(0x08, double_fault, 0);
    handler_install(0x02, nmi_fault, 0);
    // Not #NMI, #DF or #MC: none is the running task's fault.
    static const u8 generic_exceptions[] = {0x01, 0x04, 0x05, 0x07, 0x09,
                                            0x0A, 0x0B, 0x0C, 0x0F, 0x10,
                                            0x13, 0x14, 0x15};
    for (size_t i = 0; i < sizeof(generic_exceptions); i++) {
      handler_install(generic_exceptions[i], exception_fault, 0);
    }
    // The CPU checks a software interrupt's gate DPL: at 0, a ring-3 int3
    // raises #GP instead.
    handler_install(0x03, exception_fault, 3);
    // IST1-5, set up in gdt_init()
    idt[0x01].ist = 5;
    idt[0x02].ist = 4;
    idt[0x08].ist = 1;
    idt[0x0D].ist = 2;
    idt[0x0E].ist = 3;
  }
  idt_has_init = true;

  load_idt(idt);
}
