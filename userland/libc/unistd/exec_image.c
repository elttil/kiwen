// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <syscall.h>
#include <syscalls.h>
#include <tb/sv.h>
#include <unistd.h>

#include "exec_image.h"

#define PAGE_SIZE 0x1000ULL
#define STACK_SIZE 0x100000ULL
#define STACK_SIZE_MAX 0x800000ULL
#define TRAMPOLINE_CODE_OFFSET 0x800ULL

#define DYN_BASE_FLOOR 0x20000ULL
#define DYN_BASE_LIMIT 0x100000000ULL

#define ELF_MAGIC                                                              \
  "\x7F"                                                                       \
  "ELF"
#define ET_EXEC 2
#define ET_DYN 3
#define PT_LOAD 1
#define PF_X 1
#define PF_W 2
#define PF_R 4
#define PT_DYNAMIC 2
#define PT_GNU_STACK 0x6474e551
#define DT_NULL 0
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define R_X86_64_NONE 0
#define R_X86_64_RELATIVE 8

typedef struct {
  u8 e_ident[16];
  u16 e_type;
  u16 e_machine;
  u32 e_version;
  u64 e_entry;
  u64 e_phoff;
  u64 e_shoff;
  u32 e_flags;
  u16 e_ehsize;
  u16 e_phentsize;
  u16 e_phnum;
  u16 e_shentsize;
  u16 e_shnum;
  u16 e_shstrndx;
} elf_header;

typedef struct {
  u32 p_type;
  u32 p_flags;
  u64 p_offset;
  u64 p_vaddr;
  u64 p_paddr;
  u64 p_filesz;
  u64 p_memsz;
  u64 p_align;
} elf_phdr;

typedef struct {
  i64 d_tag;
  u64 d_val;
} elf_dyn;

typedef struct {
  u64 r_offset;
  u64 r_info;
  i64 r_addend;
} elf_rela;

_Static_assert(sizeof(elf_header) == 64, "ELF64 header layout");
_Static_assert(sizeof(elf_phdr) == 56, "ELF64 program header layout");
_Static_assert(sizeof(elf_dyn) == 16, "ELF64 dynamic entry layout");
_Static_assert(sizeof(elf_rela) == 24, "ELF64 RELA entry layout");

// The trampoline reads these by offset.
#define PLAN_KEEP 0
#define PLAN_KEEP_LENGTH 24
#define PLAN_MMAP_OUT 48
#define PLAN_ALLOCATOR 56
#define PLAN_ENTRY 64
#define PLAN_STACK 72
#define PLAN_MOUNTS 80
#define PLAN_MOUNTS_LENGTH 88
#define PLAN_MXCSR 96
#define PLAN_RUN_COUNT 104
#define PLAN_COPY_COUNT 112
#define PLAN_RUNS 120
#define PLAN_COPIES 504

_Static_assert(offsetof(struct exec_plan, keep) == PLAN_KEEP, "");
_Static_assert(offsetof(struct exec_plan, keep_length) == PLAN_KEEP_LENGTH, "");
_Static_assert(offsetof(struct exec_plan, mmap_out) == PLAN_MMAP_OUT, "");
_Static_assert(offsetof(struct exec_plan, allocator) == PLAN_ALLOCATOR, "");
_Static_assert(offsetof(struct exec_plan, entry) == PLAN_ENTRY, "");
_Static_assert(offsetof(struct exec_plan, stack_pointer) == PLAN_STACK, "");
_Static_assert(offsetof(struct exec_plan, mounts) == PLAN_MOUNTS, "");
_Static_assert(offsetof(struct exec_plan, mounts_length) == PLAN_MOUNTS_LENGTH,
               "");
_Static_assert(offsetof(struct exec_plan, mxcsr) == PLAN_MXCSR, "");
_Static_assert(offsetof(struct exec_plan, run_count) == PLAN_RUN_COUNT, "");
_Static_assert(offsetof(struct exec_plan, copy_count) == PLAN_COPY_COUNT, "");
_Static_assert(offsetof(struct exec_plan, runs) == PLAN_RUNS, "");
_Static_assert(offsetof(struct exec_plan, copies) == PLAN_COPIES, "");
_Static_assert(sizeof(struct exec_run) == 24 && sizeof(struct exec_copy) == 24,
               "");
_Static_assert(sizeof(struct exec_plan) <= TRAMPOLINE_CODE_OFFSET, "");
_Static_assert(1 == ERROR_SUCCESS, "the trampoline compares against 1");

#define STR(x) #x
#define XSTR(x) STR(x)

// Runs from a copy in its own page after every other mapping is gone: no
// stack, no globals, nothing but %rdi's plan. Position-independent.
__asm__(".pushsection .text\n"
        ".globl __exec_trampoline\n"
        ".globl __exec_trampoline_end\n"
        "__exec_trampoline:\n"
        "  mov %rdi, %r15\n"
        "  mov $" XSTR(
            SYS_MUNMAP_ALL_EXCEPT) ", %edi\n"
                                   "  lea " XSTR(
                                       PLAN_KEEP) "(%r15), %rsi\n"
                                                  "  mov $3, %edx\n"
                                                  "  syscall\n"
                                                  "  cmp $1, %rax\n"
                                                  "  jne 9f\n"
                                                  "  xor %r14d, %r14d\n"
                                                  "1:\n"
                                                  "  cmp " XSTR(PLAN_RUN_COUNT) "(%r15), %r14\n"
                                                                                "  jae 2f\n"
                                                                                "  imul $24, %r14, %rax\n"
                                                                                "  lea " XSTR(
                                                                                    PLAN_RUNS) "(%r15,%rax), %rax\n"
                                                                                               "  mov $" XSTR(SYS_MMAP) ", %edi\n"
                                                                                                                        "  mov 0(%rax), %rsi\n"
                                                                                                                        "  mov 8(%rax), %rdx\n"
                                                                                                                        "  mov $(" XSTR(
                                                                                                                            PROT_READ | PROT_WRITE | PROT_EXEC) "), %ebx\n"
                                                                                                                                                                "  mov $(" XSTR(MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED) "), %r8d\n"
                                                                                                                                                                                                                         "  mov $-1, %r9\n"
                                                                                                                                                                                                                         "  xor %r10d, %r10d\n"
                                                                                                                                                                                                                         "  lea " XSTR(PLAN_MMAP_OUT) "(%r15), %r12\n"
                                                                                                                                                                                                                                                      "  mov " XSTR(PLAN_ALLOCATOR) "(%r15), %r13\n"
                                                                                                                                                                                                                                                                                    "  syscall\n"
                                                                                                                                                                                                                                                                                    "  cmp $1, %rax\n"
                                                                                                                                                                                                                                                                                    "  jne 9f\n"
                                                                                                                                                                                                                                                                                    "  inc %r14\n"
                                                                                                                                                                                                                                                                                    "  jmp 1b\n"
                                                                                                                                                                                                                                                                                    "2:\n"
                                                                                                                                                                                                                                                                                    "  xor %r14d, %r14d\n"
                                                                                                                                                                                                                                                                                    "3:\n"
                                                                                                                                                                                                                                                                                    "  cmp " XSTR(
                                                                                                                                                                                                                                                                                        PLAN_COPY_COUNT) "(%r15), %r14\n"
                                                                                                                                                                                                                                                                                                         "  jae 4f\n"
                                                                                                                                                                                                                                                                                                         "  imul $24, %r14, %rax\n"
                                                                                                                                                                                                                                                                                                         "  lea " XSTR(PLAN_COPIES) "(%r15,%rax), %rax\n"
                                                                                                                                                                                                                                                                                                                                    "  mov 0(%rax), %rdi\n"
                                                                                                                                                                                                                                                                                                                                    "  mov 8(%rax), %rsi\n"
                                                                                                                                                                                                                                                                                                                                    "  mov 16(%rax), %rcx\n"
                                                                                                                                                                                                                                                                                                                                    "  cld\n"
                                                                                                                                                                                                                                                                                                                                    "  rep movsb\n"
                                                                                                                                                                                                                                                                                                                                    "  inc %r14\n"
                                                                                                                                                                                                                                                                                                                                    "  jmp 3b\n"
                                                                                                                                                                                                                                                                                                                                    "4:\n"
                                                                                                                                                                                                                                                                                                                                    "  xor %r14d, %r14d\n"
                                                                                                                                                                                                                                                                                                                                    "5:\n"
                                                                                                                                                                                                                                                                                                                                    "  cmp " XSTR(
                                                                                                                                                                                                                                                                                                                                        PLAN_RUN_COUNT) "(%r15), %r14\n"
                                                                                                                                                                                                                                                                                                                                                        "  jae 6f\n"
                                                                                                                                                                                                                                                                                                                                                        "  imul $24, %r14, %rax\n"
                                                                                                                                                                                                                                                                                                                                                        "  lea " XSTR(PLAN_RUNS) "(%r15,%rax), %rax\n"
                                                                                                                                                                                                                                                                                                                                                                                 "  mov $" XSTR(SYS_MPROTECT) ", %edi\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  mov 0(%rax), %rsi\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  mov 8(%rax), %rdx\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  mov 16(%rax), %rbx\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  syscall\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  cmp $1, %rax\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  jne 9f\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  inc %r14\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  jmp 5b\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "6:\n"
                                                                                                                                                                                                                                                                                                                                                                                                              "  mov $" XSTR(SYS_MUNMAP) ", %edi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                         "  mov " XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                             PLAN_KEEP) "+16(%r15), %rsi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  mov " XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                            PLAN_KEEP_LENGTH) "+16(%r15), %rdx\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                              "  syscall\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                              "  mov $" XSTR(SYS_MPROTECT) ", %edi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           "  mov " XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               PLAN_KEEP) "(%r15), %rsi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          "  mov " XSTR(PLAN_KEEP_LENGTH) "(%r15), %rdx\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          "  mov $(" XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              PROT_READ |
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              PROT_EXEC) "), %ebx\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         "  syscall\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         "  cmp $1, %rax\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         "  jne 9f\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         "  mov $" XSTR(SYS_SET_FSBASE) ", %edi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  xor %esi, %esi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  syscall\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  fninit\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  ldmxcsr " XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            PLAN_MXCSR) "(%r15)\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm0, %xmm0\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm1, %xmm1\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm2, %xmm2\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm3, %xmm3\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm4, %xmm4\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm5, %xmm5\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm6, %xmm6\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm7, %xmm7\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm8, %xmm8\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm9, %xmm9\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm10, %xmm10\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm11, %xmm11\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm12, %xmm12\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm13, %xmm13\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm14, %xmm14\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  pxor %xmm15, %xmm15\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  mov " XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            PLAN_STACK) "(%r15), %rsp\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        "  mov " XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            PLAN_MOUNTS) "(%r15), %r12\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         "  mov " XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             PLAN_MOUNTS_LENGTH) "(%r15), %r13\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 "  pushq " XSTR(PLAN_ENTRY) "(%r15)\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %eax, %eax\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %ebx, %ebx\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %ecx, %ecx\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %edx, %edx\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %esi, %esi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %edi, %edi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %ebp, %ebp\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %r8d, %r8d\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %r9d, %r9d\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %r10d, %r10d\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %r11d, %r11d\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %r14d, %r14d\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  xor %r15d, %r15d\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  ret\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "9:\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             "  mov $" XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 SYS_EXIT) ", %edi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           "  mov $" XSTR(
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               EXEC_TRAMPOLINE_EXIT_CODE) ", %esi\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          "  syscall\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          "  ud2\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          "__exec_trampoline_end:\n"
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          ".popsection\n");

extern const u8 __exec_trampoline[];
extern const u8 __exec_trampoline_end[];

struct span {
  u64 start;
  u64 end;
  u64 prot;
};

static u64 segment_prot(u32 flags) {
  u64 prot = 0;
  prot |= (flags & PF_R) ? PROT_READ : 0;
  prot |= (flags & PF_W) ? PROT_WRITE : 0;
  prot |= (flags & PF_X) ? PROT_EXEC : 0;
  return prot ? prot : PROT_READ;
}

static u64 align_down(u64 x) {
  return x & ~(PAGE_SIZE - 1);
}

static bool align_up(u64 x, u64 *out) {
  if (__builtin_add_overflow(x, PAGE_SIZE - 1, out)) {
    return false;
  }
  *out = align_down(*out);
  return true;
}

static void read_phdr(const u8 *blob, const elf_header *h, u16 i,
                      elf_phdr *out) {
  memcpy(out, blob + h->e_phoff + (u64)i * sizeof(*out), sizeof(*out));
}

// Where the file bytes backing [vaddr, vaddr + size) start in the blob.
static bool file_offset_of(const u8 *blob, size_t length, const elf_header *h,
                           u64 vaddr, u64 size, u64 *out) {
  u64 end;
  if (__builtin_add_overflow(vaddr, size, &end)) {
    return false;
  }
  for (u16 i = 0; i < h->e_phnum; i++) {
    elf_phdr ph;
    read_phdr(blob, h, i, &ph);
    if (PT_LOAD != ph.p_type || vaddr < ph.p_vaddr ||
        end - ph.p_vaddr > ph.p_filesz) {
      continue;
    }
    u64 offset = ph.p_offset + (vaddr - ph.p_vaddr);
    u64 offset_end;
    if (__builtin_add_overflow(offset, size, &offset_end) ||
        offset_end > length) {
      return false;
    }
    *out = offset;
    return true;
  }
  return false;
}

// Checks every relocation, and with `image` patches them into it.
static err_t relocate(const u8 *blob, size_t length, const elf_header *h,
                      u64 base, u8 *image) {
  for (u16 i = 0; i < h->e_phnum; i++) {
    elf_phdr ph;
    read_phdr(blob, h, i, &ph);
    if (PT_DYNAMIC != ph.p_type) {
      continue;
    }
    u64 dynamic_end;
    if (__builtin_add_overflow(ph.p_offset, ph.p_filesz, &dynamic_end) ||
        dynamic_end > length) {
      return ERROR_INVALID_ELF_HEADER;
    }
    u64 rela = 0, relasz = 0, relaent = sizeof(elf_rela);
    for (u64 j = 0; j < ph.p_filesz / sizeof(elf_dyn); j++) {
      elf_dyn dyn;
      memcpy(&dyn, blob + ph.p_offset + j * sizeof(dyn), sizeof(dyn));
      if (DT_NULL == dyn.d_tag) {
        break;
      }
      if (DT_RELA == dyn.d_tag) {
        rela = dyn.d_val;
      }
      if (DT_RELASZ == dyn.d_tag) {
        relasz = dyn.d_val;
      }
      if (DT_RELAENT == dyn.d_tag) {
        relaent = dyn.d_val;
      }
    }
    if (0 == relasz) {
      continue;
    }
    u64 table;
    if (sizeof(elf_rela) != relaent || 0 != relasz % relaent ||
        !file_offset_of(blob, length, h, rela, relasz, &table)) {
      return ERROR_INVALID_ELF_HEADER;
    }
    for (u64 off = 0; off < relasz; off += relaent) {
      elf_rela r;
      memcpy(&r, blob + table + off, sizeof(r));
      u64 type = r.r_info & 0xFFFFFFFF;
      if (R_X86_64_NONE == type) {
        continue;
      }
      // The patch lands in the blob copy, so it needs a file byte to land in.
      u64 target;
      if (R_X86_64_RELATIVE != type ||
          !file_offset_of(blob, length, h, r.r_offset, sizeof(u64), &target)) {
        return ERROR_INVALID_ELF_HEADER;
      }
      if (image) {
        u64 value = base + (u64)r.r_addend;
        memcpy(image + target, &value, sizeof(value));
      }
    }
  }
  return ERROR_SUCCESS;
}

struct layout {
  elf_header header;
  struct span runs[EXEC_MAX_SEGMENTS];
  u32 run_count;
  u64 span_start;
  u64 span_end;
  u64 stack_size;
  u64 file_end;
};

// Unbiased: an ET_DYN's addresses still need the base added.
static err_t parse(const u8 *blob, size_t length, struct layout *out) {
  elf_header *h = &out->header;
  if (length < sizeof(*h) || 0 != memcmp(blob, ELF_MAGIC, 4)) {
    return ERROR_INVALID_ELF_HEADER;
  }
  memcpy(h, blob, sizeof(*h));
  u64 table_end;
  if ((ET_EXEC != h->e_type && ET_DYN != h->e_type) ||
      sizeof(elf_phdr) != h->e_phentsize ||
      __builtin_add_overflow(h->e_phoff, (u64)h->e_phnum * sizeof(elf_phdr),
                             &table_end) ||
      table_end > length) {
    return ERROR_INVALID_ELF_HEADER;
  }

  out->run_count = 0;
  out->stack_size = STACK_SIZE;
  out->file_end = 0;
  for (u16 i = 0; i < h->e_phnum; i++) {
    elf_phdr ph;
    read_phdr(blob, h, i, &ph);
    if (PT_GNU_STACK == ph.p_type && ph.p_memsz > out->stack_size) {
      u64 size = ph.p_memsz < STACK_SIZE_MAX ? ph.p_memsz : STACK_SIZE_MAX;
      out->stack_size = (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    }
    if (PT_LOAD != ph.p_type || 0 == ph.p_memsz) {
      continue;
    }
    u64 file_end, memory_end, end;
    if (ph.p_filesz > ph.p_memsz ||
        __builtin_add_overflow(ph.p_offset, ph.p_filesz, &file_end) ||
        file_end > length ||
        __builtin_add_overflow(ph.p_vaddr, ph.p_memsz, &memory_end) ||
        !align_up(memory_end, &end) || EXEC_MAX_SEGMENTS == out->run_count) {
      return ERROR_INVALID_ELF_HEADER;
    }
    if (file_end > out->file_end) {
      out->file_end = file_end;
    }
    // Sorted by start, merging spans that share a page: each run is one
    // MAP_FIXED mapping, and two cannot claim the same page.
    struct span s = {align_down(ph.p_vaddr), end, segment_prot(ph.p_flags)};
    u32 at = 0;
    while (at < out->run_count && out->runs[at].start <= s.start) {
      at++;
    }
    if (at > 0 && out->runs[at - 1].end > s.start) {
      struct span *prev = &out->runs[at - 1];
      prev->end = (s.end > prev->end) ? s.end : prev->end;
      prev->prot |= s.prot;
    } else {
      memmove(&out->runs[at + 1], &out->runs[at],
              (out->run_count - at) * sizeof(struct span));
      out->runs[at] = s;
      out->run_count++;
    }
  }
  // A later run can now overlap the one merged into before it.
  u32 merged = 0;
  for (u32 i = 0; i < out->run_count; i++) {
    if (merged > 0 && out->runs[merged - 1].end > out->runs[i].start) {
      if (out->runs[i].end > out->runs[merged - 1].end) {
        out->runs[merged - 1].end = out->runs[i].end;
      }
      out->runs[merged - 1].prot |= out->runs[i].prot;
    } else {
      out->runs[merged++] = out->runs[i];
    }
  }
  out->run_count = merged;
  if (0 == out->run_count) {
    return ERROR_INVALID_ELF_HEADER;
  }
  out->span_start = out->runs[0].start;
  out->span_end = out->runs[out->run_count - 1].end;

  bool entry_mapped = false;
  for (u32 i = 0; i < out->run_count; i++) {
    entry_mapped |=
        (out->runs[i].start <= h->e_entry && h->e_entry < out->runs[i].end);
  }
  if (!entry_mapped) {
    return ERROR_INVALID_ELF_HEADER;
  }
  return relocate(blob, length, h, 0, NULL);
}

bool __exec_table_range(const void *head, size_t n, u64 *out_offset,
                        u64 *out_length) {
  elf_header h;
  u64 end;
  if (n < sizeof(h)) {
    return false;
  }
  if (0 != memcmp(head, ELF_MAGIC, 4)) {
    return false;
  }
  memcpy(&h, head, sizeof(h));
  if (sizeof(elf_phdr) != h.e_phentsize) {
    return false;
  }
  // Nothing to load.
  if (0 == h.e_phnum) {
    return false;
  }
  u64 length = (u64)h.e_phnum * sizeof(elf_phdr);
  if (__builtin_add_overflow(h.e_phoff, length, &end)) {
    return false;
  }
  *out_offset = h.e_phoff;
  *out_length = length;
  return true;
}

bool __exec_file_extent(const void *table, u64 offset, u64 length,
                        size_t *out) {
  u64 extent = offset + length;
  for (u64 at = 0; at < length; at += sizeof(elf_phdr)) {
    elf_phdr ph;
    u64 file_end;
    memcpy(&ph, (const u8 *)table + at, sizeof(ph));
    if (PT_LOAD != ph.p_type) {
      continue;
    }
    if (__builtin_add_overflow(ph.p_offset, ph.p_filesz, &file_end)) {
      return false;
    }
    if (file_end > extent) {
      extent = file_end;
    }
  }
  *out = extent;
  return true;
}

static err_t choose_base(const struct layout *l, u64 *out) {
  if (ET_DYN != l->header.e_type) {
    if (l->span_start < MAP_FIXED_FLOOR || l->span_end > MAP_FIXED_LIMIT) {
      return ERROR_INVALID_ELF_HEADER;
    }
    *out = 0;
    return ERROR_SUCCESS;
  }
  u64 span = l->span_end - l->span_start;
  if (span > DYN_BASE_LIMIT - DYN_BASE_FLOOR) {
    return ERROR_INVALID_ELF_HEADER;
  }
  u64 r;
  randomfill(&r, sizeof(r));
  u64 slots = (DYN_BASE_LIMIT - DYN_BASE_FLOOR - span) / PAGE_SIZE + 1;
  *out = DYN_BASE_FLOOR + (r % slots) * PAGE_SIZE - l->span_start;
  return ERROR_SUCCESS;
}

static bool overlaps_image(const struct layout *l, u64 base, u64 start,
                           u64 length) {
  for (u32 i = 0; i < l->run_count; i++) {
    if (start < base + l->runs[i].end &&
        base + l->runs[i].start < start + length) {
      return true;
    }
  }
  return false;
}

// A mapping that the image's own addresses will not need. The rejects are
// held until the end so each retry lands somewhere new.
static err_t map_clear_of(int allocator, const struct layout *l, u64 base,
                          u64 length, int prot, int flags, void **out) {
  void *rejected[4];
  u32 count = 0;
  err_t e;
  for (;;) {
    void *p;
    if (ERROR_SUCCESS !=
        (e = sa_mmap_from(allocator, NULL, length, prot, flags, -1, 0, &p))) {
      break;
    }
    if (!overlaps_image(l, base, (u64)p, length)) {
      *out = p;
      break;
    }
    if (4 == count) {
      UNUSED(sa_munmap(p, length));
      e = ERROR_EXHAUSTED;
      break;
    }
    rejected[count++] = p;
  }
  for (u32 i = 0; i < count; i++) {
    UNUSED(sa_munmap(rejected[i], length));
  }
  return e;
}

static char **push_strings(u8 *top, const struct sv *s, u32 count) {
  u8 *p = top;
  for (u32 i = 0; i < count; i++) {
    p -= sv_length(s[i]) + 1;
  }
  char **array = (char **)(((u64)p & ~(u64)7) - (count + 1) * sizeof(char *));
  p = top;
  for (u32 i = 0; i < count; i++) {
    size_t n = sv_length(s[i]);
    p -= n + 1;
    memcpy(p, sv_buffer(s[i]), n);
    p[n] = '\0';
    array[i] = (char *)p;
  }
  array[count] = NULL;
  return array;
}

static bool stack_fits(u64 stack_size, const struct sv *args, u32 nargs,
                       const struct sv *envs, u32 nenvs, u64 mounts_length) {
  // Alignment in push_strings() and build_stack(), then argc/argv/envp/pad.
  u64 total = 0x40 + mounts_length;
  total += ((u64)nargs + nenvs + 2) * sizeof(char *);
  for (u32 i = 0; i < nargs; i++) {
    total += sv_length(args[i]) + 1;
  }
  for (u32 i = 0; i < nenvs; i++) {
    total += sv_length(envs[i]) + 1;
  }
  return total <= stack_size;
}

// Lays out what crt0's _start reads: argc, argv, envp at the stack pointer,
// and the mount table, which the trampoline hands over in r12/r13.
static u64 build_stack(u8 *stack, u64 stack_size, const struct sv *args,
                       u32 nargs, const struct sv *envs, u32 nenvs,
                       const void *mounts, u64 mounts_length, u64 *mounts_out) {
  u8 *top = stack + stack_size;
  char **envp = push_strings(top, envs, nenvs);
  char **argv = push_strings((u8 *)envp, args, nargs);
  u8 *p = (u8 *)argv;
  *mounts_out = 0;
  if (mounts && mounts_length > 0) {
    p -= mounts_length;
    memcpy(p, mounts, mounts_length);
    *mounts_out = (u64)p;
  }
  u64 *sp = (u64 *)(((u64)p - 0x1E) & ~(u64)0xF);
  *--sp = 0;
  *--sp = (u64)envp;
  *--sp = (u64)argv;
  *--sp = nargs;
  return (u64)sp;
}

// The plan lives in keep[0], so that goes last.
void __exec_abandon(struct exec_plan *plan) {
  for (int i = 2; i > 0; i--) {
    if (plan->keep[i]) {
      UNUSED(sa_munmap((void *)plan->keep[i], plan->keep_length[i]));
    }
  }
  UNUSED(sa_munmap(plan, PAGE_SIZE));
}

err_t __exec_prepare(int allocator, const void *addr, size_t length,
                     const struct sv *args, u32 nargs, const struct sv *envs,
                     u32 nenvs, const void *mounts, u64 mounts_length,
                     struct exec_plan **out) {
  const u8 *blob = addr;
  struct layout l;
  err_t e;
  if (ERROR_SUCCESS != (e = parse(blob, length, &l))) {
    return e;
  }
  if (!stack_fits(l.stack_size, args, nargs, envs, nenvs, mounts_length)) {
    return ERROR_INVALID_ARGUMENT;
  }
  u64 code_size = (u64)(__exec_trampoline_end - __exec_trampoline);
  if (code_size > PAGE_SIZE - TRAMPOLINE_CODE_OFFSET) {
    return ERROR_GENERIC_TODO;
  }
  u64 base;
  if (ERROR_SUCCESS != (e = choose_base(&l, &base))) {
    return e;
  }

  void *page;
  // Written now, run from by the trampoline, which drops write before the
  // new image starts.
  if (ERROR_SUCCESS != (e = map_clear_of(allocator, &l, base, PAGE_SIZE,
                                         PROT_READ | PROT_WRITE | PROT_EXEC,
                                         MAP_PRIVATE | MAP_ANONYMOUS, &page))) {
    return e;
  }
  struct exec_plan *plan = page;
  memset(plan, 0, sizeof(*plan));
  plan->keep[0] = (u64)page;
  plan->keep_length[0] = PAGE_SIZE;

  void *stack, *copy;
  if (ERROR_SUCCESS !=
      (e = map_clear_of(allocator, &l, base, l.stack_size,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, &stack))) {
    __exec_abandon(plan);
    return e;
  }
  plan->keep[1] = (u64)stack;
  plan->keep_length[1] = l.stack_size;
  if (ERROR_SUCCESS !=
      (e = map_clear_of(allocator, &l, base, l.file_end, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, &copy))) {
    __exec_abandon(plan);
    return e;
  }
  plan->keep[2] = (u64)copy;
  plan->keep_length[2] = l.file_end;

  memcpy(copy, blob, l.file_end);
  UNUSED(relocate(blob, length, &l.header, base, copy));

  plan->stack_pointer =
      build_stack(stack, l.stack_size, args, nargs, envs, nenvs, mounts,
                  mounts_length, &plan->mounts);
  plan->mounts_length = plan->mounts ? mounts_length : 0;
  plan->allocator = (u64)(i64)allocator;
  plan->entry = base + l.header.e_entry;
  plan->mxcsr = 0x1F80;
  for (u32 i = 0; i < l.run_count; i++) {
    plan->runs[i].address = base + l.runs[i].start;
    plan->runs[i].length = l.runs[i].end - l.runs[i].start;
    plan->runs[i].prot = l.runs[i].prot;
  }
  plan->run_count = l.run_count;
  for (u16 i = 0; i < l.header.e_phnum; i++) {
    elf_phdr ph;
    read_phdr(blob, &l.header, i, &ph);
    if (PT_LOAD != ph.p_type || 0 == ph.p_filesz) {
      continue;
    }
    struct exec_copy *c = &plan->copies[plan->copy_count++];
    c->destination = base + ph.p_vaddr;
    c->source = (u64)copy + ph.p_offset;
    c->length = ph.p_filesz;
  }
  memcpy((u8 *)page + TRAMPOLINE_CODE_OFFSET, __exec_trampoline, code_size);

  struct sv name = (nargs > 0) ? args[0] : C_TO_SV("<exec>");
  u64 name_length = sv_length(name);
  if (0 == name_length) {
    name = C_TO_SV("<exec>");
    name_length = sv_length(name);
  }
  if (name_length > PROCESS_NAME_MAX) {
    name_length = PROCESS_NAME_MAX;
  }
  if (ERROR_SUCCESS !=
      (e = sa_process_set_name_from(allocator, sv_buffer(name), name_length))) {
    __exec_abandon(plan);
    return e;
  }
  *out = plan;
  return ERROR_SUCCESS;
}

void __cloexec_close_marked(void);
void __fs_buffer_forget_all(void);

__attribute__((noreturn)) void __exec_enter(struct exec_plan *plan) {
  // The new image knows of no buffer, so none may stay attached.
  __fs_buffer_forget_all();
  __cloexec_close_marked();
  // Handlers belong to the old image; pending signals stay with the task.
  UNUSED(sa_signal_dispatch(NULL));
  for (int signo = 1; signo <= SIGNAL_MAX; signo++) {
    if (SIGNAL_KILL != signo) {
      UNUSED(sa_sigaction(signo, 0));
    }
  }
  __asm__ volatile("jmp *%1"
                   :
                   : "D"(plan), "r"((u8 *)plan + TRAMPOLINE_CODE_OFFSET));
  __builtin_unreachable();
}
