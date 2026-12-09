// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef ELF_H
#define ELF_H
#ifdef KERNEL
#include <mmu.h>
#endif
#include <stddef.h>
#include <sv.h>
#include <typedefs.h>

#define ET_DYN 3

#define PT_LOAD 1
#define PT_DYNAMIC 2

#define DT_NULL 0
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9

#define R_X86_64_NONE 0
#define R_X86_64_RELATIVE 8

#define ELF64_R_TYPE(info) ((info) & 0xFFFFFFFF)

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
} Elf64_Ehdr;

typedef struct {
  u32 p_type;
  u32 p_flags;
  u64 p_offset;
  u64 p_vaddr;
  u64 p_paddr;
  u64 p_filesz;
  u64 p_memsz;
  u64 p_align;
} Elf64_Phdr;

typedef struct {
  i64 d_tag;
  union {
    u64 d_val;
    u64 d_ptr;
  } d_un;
} Elf64_Dyn;

typedef struct {
  u64 r_offset;
  u64 r_info;
  i64 r_addend;
} Elf64_Rela;

_Static_assert(sizeof(Elf64_Ehdr) == 64, "ELF64 header layout");
_Static_assert(sizeof(Elf64_Phdr) == 56, "ELF64 program header layout");
_Static_assert(sizeof(Elf64_Dyn) == 16, "ELF64 dynamic entry layout");
_Static_assert(sizeof(Elf64_Rela) == 24, "ELF64 RELA entry layout");

// Operate on an in-memory blob, never an od: the caller is responsible
// for getting the full file into memory first (whichever way is safe
// for that source - a bounded read from a trusted kernel driver, or a
// userspace-filled blob handed to exec_mem()). Loading an ELF must never
// itself be able to block on an external reader.
// `out_virtual_bytes` (optional) receives the total address space the
// image's PT_LOADs will reserve, for a caller charging it to an allocator.
WARN_UNUSED err_t elf_parse_memory(const void *blob, size_t length,
                                   u64 *out_virtual_bytes, size_t *base);
// `alloc` pays for every PT_LOAD this reserves, and is recorded on the
// mapping each one becomes, so the page that backs it on first fault is
// charged to the same place.
WARN_UNUSED err_t elf_load_memory(const void *blob, size_t length, void **ds,
                                  void **entry, size_t base,
                                  struct object *alloc);
#endif
