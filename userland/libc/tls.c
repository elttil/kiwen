// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <tls.h>

#define PT_LOAD 1
#define PT_TLS 7
#define PT_GNU_STACK 0x6474e551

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

_Static_assert(sizeof(elf_header) == 64, "ELF64 header layout");
_Static_assert(sizeof(elf_phdr) == 56, "ELF64 program header layout");

// The linker's: this image's own ELF header, wherever it was loaded.
extern const elf_header __ehdr_start __attribute__((visibility("hidden")));

struct tls_template {
  const u8 *image;
  u64 file_size;
  u64 memory_size;
  // At least the TCB's, so the TCB is aligned too.
  u64 align;
};

static struct tls_template template;
static bool template_read;

// What the image's PT_GNU_STACK asks a thread's stack to be, or 0.
u64 __image_stack_request;

static void read_template(void) {
  template_read = true;
  template.align = _Alignof(struct tls_tcb);
  const elf_header *h = &__ehdr_start;
  if (0 != memcmp(h->e_ident, "\177ELF", 4) ||
      sizeof(elf_phdr) != h->e_phentsize) {
    return;
  }
  const elf_phdr *ph = (const elf_phdr *)((const u8 *)h + h->e_phoff);
  for (u16 i = 0; i < h->e_phnum; i++) {
    if (PT_GNU_STACK == ph[i].p_type) {
      __image_stack_request = ph[i].p_memsz;
    }
  }
  // Where the image was loaded: the segment holding the header starts at
  // file offset 0.
  uptr base = 0;
  bool based = false;
  for (u16 i = 0; i < h->e_phnum; i++) {
    if (PT_LOAD == ph[i].p_type && 0 == ph[i].p_offset) {
      base = (uptr)h - ph[i].p_vaddr;
      based = true;
    }
  }
  for (u16 i = 0; based && i < h->e_phnum; i++) {
    if (PT_TLS != ph[i].p_type) {
      continue;
    }
    template.image = (const u8 *)(base + ph[i].p_vaddr);
    template.file_size = ph[i].p_filesz;
    template.memory_size = ph[i].p_memsz;
    if (ph[i].p_align > template.align) {
      template.align = ph[i].p_align;
    }
  }
}

static u64 align_up(u64 value, u64 align) {
  return (value + align - 1) & ~(align - 1);
}

// The block's size as the linker laid out its offsets: each variable is at
// FS.BASE - this + its offset in the template.
static u64 block_size(void) {
  return align_up(template.memory_size, template.align);
}

// Bytes a TLS area needs, wherever in it the alignment puts the TCB.
static u64 area_size(void) {
  return block_size() + sizeof(struct tls_tcb) + template.align - 1;
}

static struct tls_tcb *build(u8 *area) {
  u8 *tp = (u8 *)align_up((uptr)area + block_size(), template.align);
  u8 *block = tp - block_size();
  memcpy(block, template.image, template.file_size);
  memset(block + template.file_size, 0, block_size() - template.file_size);
  struct tls_tcb *tcb = (struct tls_tcb *)tp;
  tcb->self = tcb;
  tcb->mapping = NULL;
  tcb->mapping_length = 0;
  return tcb;
}

static void set_fsbase(struct tls_tcb *tcb) {
  UNUSED(syscall(SYS_SET_FSBASE, (u64)tcb, 0, 0, 0, 0));
}

// The first thread's, static so it needs no allocator: the mount table and
// the allocator are set up after it, and may use __thread variables.
#define FIRST_AREA_SIZE 4096
static u8 first_area[FIRST_AREA_SIZE] __attribute__((aligned(64)));

void __libc_tls_init(void) {
  read_template();
  if (area_size() <= FIRST_AREA_SIZE) {
    set_fsbase(build(first_area));
  }
}

void __libc_tls_init_late(void) {
  if (area_size() <= FIRST_AREA_SIZE) {
    return;
  }
  struct tls_tcb *tcb;
  if (ERROR_SUCCESS == tls_create(&tcb)) {
    set_fsbase(tcb);
  }
}

err_t tls_create(struct tls_tcb **out) {
  if (!template_read) {
    read_template();
  }
  u64 length = align_up(area_size(), 4096);
  void *area;
  err_t e = sa_mmap(NULL, length, PROT_READ | PROT_WRITE,
                    MAP_ANONYMOUS | MAP_PRIVATE, 0, 0, &area);
  if (ERROR_SUCCESS != e) {
    return e;
  }
  struct tls_tcb *tcb = build(area);
  tcb->mapping = area;
  tcb->mapping_length = length;
  *out = tcb;
  return ERROR_SUCCESS;
}

void tls_destroy(struct tls_tcb *tcb) {
  if (tcb->mapping) {
    UNUSED(sa_munmap(tcb->mapping, tcb->mapping_length));
  }
}

struct tls_tcb *tls_self(void) {
  struct tls_tcb *tcb;
  __asm__("mov %%fs:0, %0" : "=r"(tcb));
  return tcb;
}
