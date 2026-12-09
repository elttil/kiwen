// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
// TODO: Clean this up. Right now I just want it to work.
#include <arch/amd64/gdt.h>
#include <arch/amd64/smp.h>
#include <mmu.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <typedefs.h>

struct GDTR {
  u16 limit;
  u64 address;
} __attribute__((packed));
_Static_assert(sizeof(struct GDTR) == 10, "lgdt operand");

#define GDT_ENTRY_SIZE 0x8
#define GDT_NULL_SEGMENT 0x0
#define GDT_KERNEL_CODE_SEGMENT 0x1
#define GDT_KERNEL_DATA_SEGMENT 0x2
#define GDT_USERMODE_DATA_SEGMENT 0x3
#define GDT_USERMODE_CODE_SEGMENT 0x4
#define GDT_TSS_SEGMENT 0x5
#define GDT_TSS2_SEGMENT 0x6
#define GDT_ENTRIES (GDT_TSS2_SEGMENT + 1)
_Static_assert(GDT_KERNEL_CODE_SEGMENT * GDT_ENTRY_SIZE ==
                   GDT_KERNEL_CODE_SELECTOR,
               "kernel code selector");

struct GDT_Entry {
  u16 limit_low;
  u32 base_low : 24;
  u32 accessed : 1;
  u32 read_write : 1;             // readable for code, writable for data
  u32 conforming_expand_down : 1; // conforming for code, expand down for data
  u32 code : 1;                   // 1 for code, 0 for data
  u32 code_data_segment : 1;      // should be 1 for everything but TSS and LDT
  u32 DPL : 2;                    // privilege level
  u32 present : 1;
  u32 limit_high : 4;
  u32 available : 1; // only used in software; has no effect on hardware
  u32 long_mode : 1;
  u32 big : 1;  // 32-bit opcodes for code, u32 stack for data
  u32 gran : 1; // 1 to use 4k page addressing, 0 for byte addressing
  u8 base_high;
} __attribute__((packed));
_Static_assert(sizeof(struct GDT_Entry) == GDT_ENTRY_SIZE, "GDT descriptor");

struct tss_entry {
  u32 reserved_0;
  u64 rsp[3];
  u64 reserved_1;
  u64 ist[7];
  u64 reserved_2;
  u16 reserved_3;
  u16 iopb;
} __attribute__((packed));
_Static_assert(sizeof(struct tss_entry) == 104, "64-bit TSS");
_Static_assert(offsetof(struct tss_entry, rsp) == 4, "TSS rsp0");
_Static_assert(offsetof(struct tss_entry, ist) == 36, "TSS ist1");
_Static_assert(offsetof(struct tss_entry, iopb) == 102, "TSS iopb");

// Per core: a TSS's ist[] is the stack each core's faults switch to.
struct tss_entry tss_entry[MAX_CORES];

typedef union {
  struct GDT_Entry s;
  u64 raw;
} GDT_Entry;
GDT_Entry gdt_entries[MAX_CORES][GDT_ENTRIES];

extern void *trampoline_gdt;

struct GDTR gdtr[MAX_CORES];

void load_gdt(void *gdtr);

void gdt_change_rsp0(u64 rsp0) {
  tss_entry[core_id_get()].rsp[0] = rsp0;
}

// A dedicated stack for #DF, not shared with rsp0: delivering any
// exception while the current stack is exhausted re-faults trying to push
// the frame the handler needs, and for #DF itself that is architecturally
// a triple fault. Static rather than mmu_allocate_region()'d - a real
// stack overflow is the condition this has to survive, so it must not
// depend on the allocator that overflow may be stressing. Kernel BSS is
// valid as soon as the image is loaded.
#define DF_STACK_SIZE (16 * 1024)
static u8 df_stack[MAX_CORES][DF_STACK_SIZE] __attribute__((aligned(16)));

// #GP and #PF get their own IST stacks, separate from #DF's and from each
// other: they are the likely *first* fault in a stack-exhaustion cascade
// (an unhandled external interrupt routes through #GP; a stack overflow
// through #PF on the first unmapped page below it), and running on
// guaranteed-good memory is what lets them report the real faulting
// context instead of every cascade bottoming out at #DF.
#define GP_STACK_SIZE (16 * 1024)
#define PF_STACK_SIZE (16 * 1024)
static u8 gp_stack[MAX_CORES][GP_STACK_SIZE] __attribute__((aligned(16)));
static u8 pf_stack[MAX_CORES][PF_STACK_SIZE] __attribute__((aligned(16)));

// NMI gets one with the least margin of the three: the only sender is
// panic()'s core-stop, so it arrives precisely when the kernel has
// declared itself broken and the stack it would push onto may be what
// broke. A fault there escalates to #DF and then to a triple fault,
// losing the panic output the panic exists to produce.
#define NMI_STACK_SIZE (16 * 1024)
static u8 nmi_stack[MAX_CORES][NMI_STACK_SIZE] __attribute__((aligned(16)));

// IST index is 1-7 (TSS.IST1-IST7, i.e. tss_entry.ist[index-1]); 0 means
// no stack switch, the same meaning set_idt_entry()'s `ist` field gives
// it. Must be called after write_tss()'s memset of tss_entry.
void gdt_set_ist(u8 index, u64 rsp) {
  tss_entry[core_id_get()].ist[index - 1] = rsp;
}

void *gdt_df_stack_top(void) {
  return df_stack[core_id_get()] + sizeof(df_stack[0]);
}

void *gdt_gp_stack_top(void) {
  return gp_stack[core_id_get()] + sizeof(gp_stack[0]);
}

void *gdt_pf_stack_top(void) {
  return pf_stack[core_id_get()] + sizeof(pf_stack[0]);
}

void *gdt_nmi_stack_top(void) {
  return nmi_stack[core_id_get()] + sizeof(nmi_stack[0]);
}

static void write_tss2(GDT_Entry *gdt_entry) {
  u64 base_high = ((u64)&tss_entry[core_id_get()]) >> 32;
  gdt_entry->raw = 0;
  gdt_entry->raw = base_high;
}

static void write_tss(struct GDT_Entry *gdt_entry) {
  u64 base = (u64)&tss_entry[core_id_get()];
  u32 limit = sizeof(tss_entry[0]);

  gdt_entry->limit_low = (u16)limit;
  gdt_entry->base_low = base & 0xFFFFFF;
  gdt_entry->accessed = 1;
  gdt_entry->read_write = 0;
  gdt_entry->conforming_expand_down = 0;
  gdt_entry->code = 1;
  gdt_entry->code_data_segment = 0;
  gdt_entry->DPL = 0;
  gdt_entry->present = 1;
  gdt_entry->limit_high = (limit >> 16) & 0xF;
  gdt_entry->available = 0;
  gdt_entry->long_mode = 1;
  gdt_entry->big = 0;
  gdt_entry->gran = 0;
  gdt_entry->base_high = (u8)((base & ((u64)0xff << 24)) >> 24);

  memset(&tss_entry[core_id_get()], 0, sizeof(tss_entry[0]));
  // An iopb at the TSS limit means no I/O bitmap; at 0 the TSS's own zero
  // bytes become one, granting ring 3 ports such as 0x64.
  tss_entry[core_id_get()].iopb = sizeof(tss_entry[0]);
  // TODO: This is not required on 64 bit? Why?
  // tss_entry.ss0 = GDT_KERNEL_DATA_SEGMENT * GDT_ENTRY_SIZE;
}

// paranoid_stub's FRAME_IST_PERCPU reads the slot above the top returned
static u64 paranoid_ist_top(void *stack_top, int core) {
  u64 *slot = (u64 *)stack_top - 1;
  *slot = (u64)&kernel_threads[core];
  return (u64)(slot - 1);
}

void flush_tss(void);
void gdt_init(void) {
  int core = core_id_get();
  GDT_Entry *entries = gdt_entries[core];

  // NOTE: TODO: Techinically this does not have to be zeroed and can
  // actually be used for whatever you want. Maybe do what is suggested
  // in this article to save some memory and get style points:
  // https://www.rcollins.org/Productivity/NullDescriptor.html
  entries[GDT_NULL_SEGMENT].raw = 0x0;
  entries[GDT_KERNEL_CODE_SEGMENT].raw =
      0xAF9A000000FFFF; // Kernel code segment
  entries[GDT_KERNEL_DATA_SEGMENT].raw =
      0xCF92000000FFFF; // Kernel data segment
  entries[GDT_KERNEL_CODE_SEGMENT].s.long_mode = 1;
  entries[GDT_KERNEL_DATA_SEGMENT].s.long_mode = 1;

  // Usermode code segment
  memcpy(&entries[GDT_USERMODE_CODE_SEGMENT], &entries[GDT_KERNEL_CODE_SEGMENT],
         GDT_ENTRY_SIZE);

  // Usermode data segment
  memcpy(&entries[GDT_USERMODE_DATA_SEGMENT], &entries[GDT_KERNEL_DATA_SEGMENT],
         GDT_ENTRY_SIZE);

  // Set DPL to 3 to indicate that the segment is in ring 3
  entries[GDT_USERMODE_CODE_SEGMENT].s.DPL = 3;
  entries[GDT_USERMODE_DATA_SEGMENT].s.DPL = 3;

  write_tss((struct GDT_Entry *)&entries[GDT_TSS_SEGMENT]);
  write_tss2(&entries[GDT_TSS2_SEGMENT]);
  gdt_set_ist(1, paranoid_ist_top(gdt_df_stack_top(), core));
  gdt_set_ist(2, paranoid_ist_top(gdt_gp_stack_top(), core));
  void *pf_top = gdt_pf_stack_top();
  gdt_set_ist(3, (u64)pf_top);
  gdt_set_ist(4, paranoid_ist_top(gdt_nmi_stack_top(), core));

  gdtr[core].limit = (u16)(sizeof(gdt_entries[core]) - 1);
  gdtr[core].address = (u64)entries;

  load_gdt(&gdtr[core]);
  flush_tss();
}
