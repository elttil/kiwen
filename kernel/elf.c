// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <crypto/SHA1/sha1.h>
#include <csprng.h>
#include <elf.h>
#include <mmu.h>
#include <string.h>
#include <task.h>
#include <typedefs.h>

#include <log.h>

static const u8 *phdr_at(const void *blob, const Elf64_Ehdr *header, int i) {
  return (const u8 *)blob + header->e_phoff + (u64)i * header->e_phentsize;
}

#define USERLAND_BASE 0x0000000000020000ULL
#define USERLAND_END 0x0000000100000000ULL
#define MAX_BINARY_SIZE 0x0000000010000000ULL

static inline vaddr_t get_random_base(void) {
  return csprng_core_get_uniform(
             (USERLAND_END - USERLAND_BASE - MAX_BINARY_SIZE) / PAGE_SIZE) *
             PAGE_SIZE +
         USERLAND_BASE;
}

// Where the file bytes backing [vaddr, vaddr + size) start in the blob.
static bool file_offset_of(const void *blob, size_t length,
                           const Elf64_Ehdr *header, u64 vaddr, u64 size,
                           u64 *out) {
  u64 end;
  if (__builtin_add_overflow(vaddr, size, &end)) {
    return false;
  }
  for (int i = 0; i < header->e_phnum; i++) {
    Elf64_Phdr ph;
    memcpy(&ph, phdr_at(blob, header, i), sizeof(ph));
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

// Checks every relocation, and with `apply` writes them into the loaded image.
static WARN_UNUSED err_t elf_relocate(const void *blob, size_t length,
                                      const Elf64_Ehdr *header, vaddr_t base,
                                      bool apply) {
  for (int i = 0; i < header->e_phnum; i++) {
    Elf64_Phdr ph;
    memcpy(&ph, phdr_at(blob, header, i), sizeof(ph));
    if (PT_DYNAMIC != ph.p_type) {
      continue;
    }
    u64 dynamic_end;
    if (__builtin_add_overflow(ph.p_offset, ph.p_filesz, &dynamic_end) ||
        dynamic_end > length) {
      return ERROR_INVALID_ELF_HEADER;
    }

    u64 rela = 0;
    u64 relasz = 0;
    u64 relaent = sizeof(Elf64_Rela);
    for (u64 j = 0; j < ph.p_filesz / sizeof(Elf64_Dyn); j++) {
      Elf64_Dyn dyn;
      memcpy(&dyn, (const u8 *)blob + ph.p_offset + j * sizeof(dyn),
             sizeof(dyn));
      if (DT_NULL == dyn.d_tag) {
        break;
      }
      if (DT_RELA == dyn.d_tag) {
        rela = dyn.d_un.d_ptr;
      }
      if (DT_RELASZ == dyn.d_tag) {
        relasz = dyn.d_un.d_val;
      }
      if (DT_RELAENT == dyn.d_tag) {
        relaent = dyn.d_un.d_val;
      }
    }
    if (0 == relasz) {
      continue;
    }
    if (sizeof(Elf64_Rela) != relaent || 0 != relasz % relaent) {
      return ERROR_INVALID_ELF_HEADER;
    }
    u64 table;
    if (!file_offset_of(blob, length, header, rela, relasz, &table)) {
      return ERROR_INVALID_ELF_HEADER;
    }

    for (u64 off = 0; off < relasz; off += relaent) {
      Elf64_Rela r;
      memcpy(&r, (const u8 *)blob + table + off, sizeof(r));
      if (R_X86_64_NONE == ELF64_R_TYPE(r.r_info)) {
        continue;
      }
      // File-backed only: elf_load_memory() commits those pages before
      // ring 0 writes here, and a refused fault in ring 0 is a panic.
      if (R_X86_64_RELATIVE != ELF64_R_TYPE(r.r_info)) {
        return ERROR_INVALID_ELF_HEADER;
      }
      u64 unused;
      if (!file_offset_of(blob, length, header, r.r_offset, sizeof(u64),
                          &unused)) {
        return ERROR_INVALID_ELF_HEADER;
      }
      if (apply) {
        u64 value = base + (u64)r.r_addend;
        memcpy((void *)(base + r.r_offset), &value, sizeof(value));
      }
    }
  }
  return ERROR_SUCCESS;
}

// Checks every field elf_load_memory() trusts, before task_delete_maps():
// elf_load_memory() runs after it, when an error has nowhere to return.
WARN_UNUSED err_t elf_parse_memory(const void *blob, size_t length,
                                   u64 *out_virtual_bytes, size_t *base) {
  u64 virtual_bytes = 0;
  if (length < sizeof(Elf64_Ehdr)) {
    return ERROR_INVALID_ELF_HEADER;
  }

  if (0 != memcmp(blob, "\x7F\x45\x4C\x46" /* "\x7FELF" */, 4)) {
    return ERROR_INVALID_ELF_HEADER;
  }

  Elf64_Ehdr header;
  memcpy(&header, blob, sizeof(header));

  if (sizeof(Elf64_Phdr) != header.e_phentsize) {
    return ERROR_INVALID_ELF_HEADER;
  }

  // e_phnum and e_phentsize are both 16-bit, so only the sum can overflow.
  u64 table_end;
  if (__builtin_add_overflow(header.e_phoff,
                             (u64)header.e_phnum * header.e_phentsize,
                             &table_end) ||
      table_end > length) {
    return ERROR_INVALID_ELF_HEADER;
  }

  vaddr_t b = 0;
  if (ET_DYN == header.e_type) {
    b = get_random_base();
  }

  for (int i = 0; i < header.e_phnum; i++) {
    const Elf64_Phdr *program_header =
        (const Elf64_Phdr *)phdr_at(blob, &header, i);

    if (PT_LOAD != program_header->p_type) {
      continue;
    }

    vaddr_t p_vaddr = program_header->p_vaddr + b;
    // Also keeps the align-up of p_vaddr + p_memsz from wrapping.
    if (p_vaddr < MMU_USER_SPACE_FLOOR) {
      return ERROR_INVALID_ELF_HEADER;
    }
    if (!mmu_is_user_range((void *)p_vaddr, program_header->p_memsz)) {
      return ERROR_INVALID_ELF_HEADER;
    }

    if (program_header->p_filesz > program_header->p_memsz) {
      return ERROR_INVALID_ELF_HEADER;
    }

    u64 segment_end;
    if (__builtin_add_overflow((u64)program_header->p_offset,
                               (u64)program_header->p_filesz, &segment_end) ||
        segment_end > length) {
      return ERROR_INVALID_ELF_HEADER;
    }

    // The same span elf_load_memory() hands mmu_allocate_region(), so a
    // caller charging for the image charges exactly what gets reserved.
    u64 vaddr = p_vaddr;
    u64 aligned_base = vaddr - (vaddr % 0x1000);
    virtual_bytes += (u64)align_up_ptr(
                         (void *)(vaddr + program_header->p_memsz), PAGE_SIZE) -
                     aligned_base;
  }

  TRY(elf_relocate(blob, length, &header, b, false));

  ASSIGN_PTR(out_virtual_bytes, virtual_bytes);
  ASSIGN_PTR(base, b);
  return ERROR_SUCCESS;
}

// TODO: `base` is discarded, as the re-parse picks a fresh ET_DYN base, and
// no caller reads `ds`.
WARN_UNUSED err_t elf_load_memory(const void *blob, size_t length, void **ds,
                                  void **entry, size_t base,
                                  struct object *alloc) {
  // Every bound the loop below relies on comes from here.
  TRY(elf_parse_memory(blob, length, NULL, &base));

  Elf64_Ehdr header;
  memcpy(&header, blob, sizeof(header));

  vaddr_t end_of_code = 0;
  for (int i = 0; i < header.e_phnum; i++) {
    const Elf64_Phdr *program_header =
        (const Elf64_Phdr *)phdr_at(blob, &header, i);

    if (PT_LOAD != program_header->p_type) {
      continue;
    }

    u64 p_memsz = program_header->p_memsz;
    u64 p_vaddr = program_header->p_vaddr + base;

    u64 p_vaddr_aligned = p_vaddr - (p_vaddr % 0x1000);
    u64 pages_to_allocate =
        (u64)align_up_ptr((void *)(p_vaddr + p_memsz), PAGE_SIZE);
    pages_to_allocate -= p_vaddr_aligned;
    pages_to_allocate /= 0x1000;

    // Split at p_filesz. The prefix is what the memcpy below writes, and it
    // is written from ring 0, inside the kernel, past exec's point of no
    // return - so it is allocated eagerly here, where a refusal is an error
    // return, rather than left to fault where a refusal would have nothing
    // to unwind to. The remainder is .bss, touched only by the program
    // itself, so it stays lazy and its faults are refusable.
    //
    // Pass the already-page-aligned start, not the raw p_vaddr:
    // mmu_allocate_region() has its own fixup for an unaligned address,
    // but it rounds the *length* up by a flat PAGE_SIZE rather than by the
    // actual remainder. Composing both over-allocates by up to a page and
    // clobbers the next segment's first page whenever a PT_LOAD vaddr does
    // not land on a boundary.
    u64 file_end = (u64)align_up_ptr(
        (void *)(p_vaddr + program_header->p_filesz), PAGE_SIZE);
    u64 eager_bytes = file_end - p_vaddr_aligned;
    u64 lazy_bytes = (p_vaddr_aligned + pages_to_allocate * 0x1000) - file_end;

    if (eager_bytes > 0) {
      if (!mmu_allocate_region((void *)p_vaddr_aligned, eager_bytes,
                               MMU_FLAG_RW | MMU_FLAG_USER, alloc)) {
        return ERROR_NO_MEMORY;
      }
    }
    if (lazy_bytes > 0) {
      if (!mmu_allocate_region((void *)file_end, lazy_bytes,
                               MMU_FLAG_RW | MMU_FLAG_USER |
                                   MMU_FLAG_FAKE_ALLOCATION,
                               alloc)) {
        return ERROR_NO_MEMORY;
      }
    }
    TRY(task_add_image_mapping((void *)p_vaddr_aligned,
                               pages_to_allocate * 0x1000, alloc));

    // mmu_allocate_region() hands back whatever was in the frames, so a
    // page reaching userland unzeroed leaks another process's memory - and
    // the slack past p_filesz is .bss, which must read as zero. The lazy
    // half needs none of this: mmu_check_fake_allocation() zeroes each page
    // as it faults.
    if (eager_bytes > 0) {
      memset((void *)p_vaddr_aligned, 0, eager_bytes);
    }

    vaddr_t e = p_vaddr + p_memsz;
    if (e > end_of_code) {
      end_of_code = e;
    }

    memcpy((void *)p_vaddr, (const u8 *)blob + program_header->p_offset,
           program_header->p_filesz);
  }

  TRY(elf_relocate(blob, length, &header, base, true));

  if (ds) {
    *ds = (void *)end_of_code;
  }
  header.e_entry += base;
  ASSIGN_PTR(entry, (void *)header.e_entry);
  return ERROR_SUCCESS;
}
