// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#define NOB_IMPLEMENTATION
#include "nob.h"

#define FLAG_IMPLEMENTATION
#include "./flag.h"

#include "arch/includes/kernel_stack.h"

char *asm_files[] = {
    "arch/amd64/spinlock.s",    "arch/amd64/ticket_lock.s",
    "arch/amd64/smp_asm.s",     "arch/amd64/idt_asm.s",
    "arch/amd64/io.s",          "arch/amd64/boot.s",
    "arch/amd64/msr.s",         "arch/amd64/regs.s",
    "arch/amd64/task_switch.s", "arch/amd64/smap_asm.s",
};

char *c_files[] = {
    "channel.c",
    "object.c",
    "dma.c",
    "shm.c",
    "io_port.c",
    "irq.c",
    "mmio.c",
    "pci.c",
    "kpoll.c",
    "timer.c",
    "sb.c",
    "fonts.c",
    "error_name.c",
    "buffer.c",
    "arch/amd64/smap.c",
    "arch/amd64/smep.c",
    "arch/amd64/hwrng.c",
    "arch/amd64/mmu.c",
    "frame.c",
    "arch/amd64/tlb.c",
    "arch/amd64/ioapic.c",
    "arch/amd64/mptable.c",
    "acpi/acpi_host.c",
    "acpi/acpi_routing.c",
    "sa_assert.c",
    "kmalloc.c",
    "kheap.c",
    "crypto/ChaCha20/chacha20.c",
    "crypto/SHA1/sha1.c",
    "csprng.c",
    "arch/amd64/idt.c",
    "arch/amd64/signal.c",
    "arch/amd64/fpu.c",
    "drivers/framebuffer.c",
    "ringbuffer.c",
    "log.c",
    "arch/amd64/gdt.c",
    "task.c",
    "alloc.c",
    "signal.c",
    "group.c",
    "mapping.c",
    "futex.c",
    "rwlock.c",
    "ubuf.c",
    "exec.c",
    "usage.c",
    "panic.c",
    "sv.c",
    "ctype.c",
    "arch/amd64/apic.c",
    "arch/amd64/smp.c",
    "arch/amd64/acpi.c",
    "arch/amd64/vtd.c",
    "arch/amd64/hpet.c",
    "elf.c",
    "ubsan.c",
    "syscall.c",
    "kernel.c",
    "drivers/serial.c",
    "kprintf.c",
    "string.c",
};

#define ARRAY_LEN(array) ((sizeof(array)) / (sizeof(array[0])))

#define USES_GCC 1

#ifdef USES_GCC
#define CC "x86_64-salsola-gcc"
#define AR "x86_64-salsola-ar"
#define AS "nasm"
#else // USES_GCC
#define CC "cproc"
#define AR "ar"
#define AS "nasm"
#endif // USES_GCC

#define TARGET "salsola"

char *code_file_to_obj(char *file) {
  char *const obj = strdup(file);
  char *p = obj;
  for (; *p; p++)
    ;
  assert(p != obj);
  p--;
  assert('c' == *p || 's' == *p);
  *p = 'o';
  return obj;
}

bool release_build = false;
bool really_fast_build = false;
bool small_build = false;
bool ubsan = true;
bool compress_flag = false;
bool debug = false;
bool flag_ramdisk_iso = false;
bool analyze = false;

/* Just appends -flto to LD and CC and removes stupid warnings */
bool uses_lto = false;

char *ld_flags[] = {
    "-shared",
    "-ffreestanding",
    "-nostdlib",
};

char *gcc_flags[] = {
    "-mcmodel=large",
    "-ffreestanding",
    "-mgeneral-regs-only",
    "-mno-red-zone",
};

// clang-format off
char *c_flags[] = {
    "-std=c11",
    "-Wpedantic",
    "-DKERNEL",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-I./arch/includes/",
    "-I.",
    "-I../include/",
    "-isystem",
    "./acpi/uACPI/include/",
    "-Werror=vla",
    "-Wformat=2",
    "-Wformat-signedness",
    "-Wundef",
    "-Wcast-align",
    "-Wnull-dereference",
    "-Wduplicated-cond",
    "-Wduplicated-branches",
    "-Wlogical-op",
    "-Wswitch-enum",
    "-Wimplicit-fallthrough=5",
    "-Walloca",
    "-Warray-bounds=2",
    "-Wstrict-overflow=2",
    "-Wdangling-pointer=2",
    "-Wshift-overflow=2",
    "-Wnested-externs",
    "-Wold-style-definition",
    "-Wpointer-arith",
    "-Wredundant-decls",
    "-Wshadow",
    "-Wcast-qual",
    "-Wstrict-prototypes",
    "-Wmissing-prototypes",
    "-Wwrite-strings",
    "-Wconversion",
    "-Wsign-conversion",
    "-Wswitch-default",
    "-Wunused-macros",
    "-Wbad-function-cast",
};
// clang-format on

#define FRAME_LIMIT (KERNEL_STACK_SIZE / 32)

void append_stack_flags(Nob_Cmd *cmd) {
  nob_cmd_append(cmd, nob_temp_sprintf("-Wframe-larger-than=%d", FRAME_LIMIT),
                 nob_temp_sprintf("-Wstack-usage=%d", FRAME_LIMIT));
}

#define UACPI_NOB "acpi/nob"
#define UACPI_ARCHIVE "acpi/libuacpi.a"

bool build_uacpi_nob(void) {
  const char *inputs[] = {UACPI_NOB ".c", "nob.h"};
  if (!nob_needs_rebuild(UACPI_NOB, inputs, ARRAY_LEN(inputs))) {
    return true;
  }
  Nob_Cmd cmd = {0};
  nob_cmd_append(&cmd, NOB_REBUILD_URSELF(UACPI_NOB, UACPI_NOB ".c"));
  return nob_cmd_run(&cmd);
}

bool build_uacpi(void) {
  if (!build_uacpi_nob()) {
    return false;
  }
  Nob_Cmd cmd = {0};
  nob_cmd_append(&cmd, UACPI_NOB, CC, AR);
#if USES_GCC
  nob_da_append_many(&cmd, gcc_flags, ARRAY_LEN(gcc_flags));
#endif // USES_GCC
  if (debug) {
    nob_cmd_append(&cmd, "-ggdb");
  }
  return nob_cmd_run(&cmd);
}

int format_files(Nob_File_Paths *files, Nob_Procs *procs) {
  if (0 == files->count) {
    return 1;
  }
  Nob_Cmd cmd = {0};
  nob_cmd_append(&cmd, "clang-format", "-i");
  nob_da_append_many(&cmd, files->items, files->count);
  if (!nob_cmd_run(&cmd, .async = procs)) {
    return 1;
  }
  return 0;
}

int build_c_file(char *file, char *object_output, Nob_Procs *procs,
                 int *did_rebuild) {
  int rebuild_is_needed = analyze ? 1 : nob_needs_rebuild1(object_output, file);
  assert(rebuild_is_needed >= 0);
  if (!rebuild_is_needed) {
    if (did_rebuild) {
      *did_rebuild = 0;
    }
    return 0;
  }
  if (did_rebuild) {
    *did_rebuild = 1;
  }

  Nob_Cmd cmd = {0};
  nob_cmd_append(&cmd, CC, "-o", object_output, "-c", file);
  nob_da_append_many(&cmd, c_flags, ARRAY_LEN(c_flags));
  append_stack_flags(&cmd);

#if USES_GCC
  nob_da_append_many(&cmd, gcc_flags, ARRAY_LEN(gcc_flags));
#endif // USES_GCC

  if (ubsan) {
#if USES_GCC
    nob_cmd_append(&cmd, "-fsanitize=vla-bound,shift-exponent,pointer-overflow,"
                         "shift,signed-integer-overflow,bounds");
#endif // USES_GCC
  }
  if (release_build) {
    nob_cmd_append(&cmd, "-O2");
  }

  if (debug) {
    nob_cmd_append(&cmd, "-ggdb");
  }
  if (small_build) {
    nob_cmd_append(&cmd, "-Oz");
  }
  if (really_fast_build) {
    nob_cmd_append(&cmd, "-O3");
  }
  if (uses_lto) {
    nob_cmd_append(&cmd, "-flto=auto");
  }
  if (analyze) {
    nob_cmd_append(&cmd, "-fanalyzer", "-Wno-error");
  }

  if (!nob_cmd_run(&cmd, .async = procs)) {
    return 1;
  }
  return 0;
}

char *asm_flags[] = {
    "-g",
    "-felf64",
};

int build_asm_file(char *file, char *object_output, Nob_Procs *procs) {
  int rebuild_is_needed = nob_needs_rebuild1(object_output, file);
  assert(rebuild_is_needed >= 0);
  if (!rebuild_is_needed) {
    return 0;
  }

  Nob_Cmd cmd = {0};
  nob_cmd_append(&cmd, AS);
  nob_da_append_many(&cmd, asm_flags, ARRAY_LEN(asm_flags));
  nob_cmd_append(&cmd, "-o", object_output, file);
  if (!nob_cmd_run(&cmd, .async = procs)) {
    return 1;
  }
  return 0;
}

void rm_object(char *file) {
  char *object_output = code_file_to_obj(file);
  nob_delete_file(object_output);
  free(object_output);
}

int create_iso_file(const char *isodir_path, bool compress) {
  int rebuild_is_needed = nob_needs_rebuild1(TARGET ".iso", TARGET ".elf");
  if (!rebuild_is_needed) {
    return 1;
  }

  char t[256];
  snprintf(t, sizeof(t), "%s/boot/", isodir_path);

  Nob_Cmd cmd = {0};
  nob_cmd_append(&cmd, "mv", TARGET ".elf", t);
  if (!nob_cmd_run(&cmd)) {
    return 0;
  }

  // TODO: Check compression --compress=no|xz|gz|lzo
  if (compress) {
    nob_cmd_append(&cmd, "grub-mkrescue", "--compress=xz", "-o", TARGET ".iso",
                   isodir_path);
  } else {
    nob_cmd_append(&cmd, "grub-mkrescue", "-o", TARGET ".iso", isodir_path);
  }
  if (!nob_cmd_run(&cmd)) {
    return 0;
  }

  snprintf(t, sizeof(t), "%s/boot/" TARGET ".elf", isodir_path);
  nob_cmd_append(&cmd, "ln", t, TARGET ".elf");
  if (!nob_cmd_run(&cmd)) {
    return 0;
  }
  return 1;
}

void usage(const char *program, FILE *stream) {
  fprintf(stream, "Usage: %s [OPTIONS] [--] [ARGS]\n", program);
  fprintf(stream, "OPTIONS:\n");
  flag_print_options(stream);
}

int main(int argc, char **argv) {
  NOB_GO_REBUILD_URSELF_PLUS(argc, argv, "arch/includes/kernel_stack.h");

  bool flag_clean = false;
  bool flag_build = true;
  bool flag_build_override = false;

  flag_bool_var(&flag_clean, "clean", false, "Boolean flag");
  flag_bool_var(&flag_build_override, "build", false, "Boolean flag");
  flag_bool_var(&release_build, "release", false, "Boolean flag");
  flag_bool_var(&really_fast_build, "fast", false, "Boolean flag");
  flag_bool_var(&uses_lto, "lto", false, "Boolean flag");
  flag_bool_var(&debug, "debug", true, "Boolean flag");
  flag_bool_var(&small_build, "small", false, "Boolean flag");
  flag_bool_var(&ubsan, "ubsan", true, "Boolean flag");
  flag_bool_var(&flag_ramdisk_iso, "ramdisk", false, "Boolean flag");
  flag_bool_var(&compress_flag, "compress", false, "Boolean flag");
  flag_bool_var(&analyze, "analyze", false,
                "Recompile everything under -fanalyzer; findings do not fail "
                "the build");

  if (!flag_parse(argc, argv)) {
    usage(argv[0], stderr);
    flag_print_error(stderr);
    return 1;
  }

  argc = flag_rest_argc();
  argv = flag_rest_argv();

  if (flag_clean) {
    flag_build = false;
  }

  if (release_build) {
    ubsan = false;
  }

  if (really_fast_build) {
    ubsan = false;
    uses_lto = true;
  }

  if (small_build) {
    ubsan = false;
    uses_lto = true;
  }

  if (release_build || really_fast_build || uses_lto || small_build) {
    flag_build_override = true;
  }

  if (!flag_build) {
    flag_build = flag_build_override;
  }

  if (flag_clean) {
    for (int i = 0; i < ARRAY_LEN(c_files); i++) {
      rm_object(c_files[i]);
    }
    for (int i = 0; i < ARRAY_LEN(asm_files); i++) {
      rm_object(asm_files[i]);
    }
    nob_delete_file(TARGET ".elf");
    nob_delete_file(TARGET ".iso");
    if (nob_file_exists(UACPI_NOB)) {
      Nob_Cmd cmd = {0};
      nob_cmd_append(&cmd, UACPI_NOB, "-clean");
      nob_cmd_run(&cmd);
    }
  }

  if (!flag_build) {
    return 0;
  }

  Nob_Cmd cmd = {0};
  nob_cmd_append(&cmd, CC, "-T", "linker.ld", "-o", TARGET ".elf");

  nob_da_append_many(&cmd, ld_flags, ARRAY_LEN(ld_flags));
  if (uses_lto) {
    nob_cmd_append(&cmd, "-flto=auto");
  }
  if (debug) {
    nob_cmd_append(&cmd, "-ggdb");
  }
  nob_da_append_many(&cmd, c_flags, ARRAY_LEN(c_flags));
  append_stack_flags(&cmd);
#if USES_GCC
  nob_da_append_many(&cmd, gcc_flags, ARRAY_LEN(gcc_flags));
#endif // USES_GCC

  Nob_File_Paths objects = {0};
  Nob_File_Paths changed_files = {0};

  Nob_Procs procs = {0};
  for (int i = 0; i < ARRAY_LEN(c_files); i++) {
    char *object_output = code_file_to_obj(c_files[i]);
    int did_rebuild;
    assert(0 == build_c_file(c_files[i], object_output, &procs, &did_rebuild));
    nob_da_append(&objects, object_output);
    if (did_rebuild) {
      nob_da_append(&changed_files, c_files[i]);
    }
  }
  for (int i = 0; i < ARRAY_LEN(asm_files); i++) {
    char *object_output = code_file_to_obj(asm_files[i]);
    assert(0 == build_asm_file(asm_files[i], object_output, &procs));
    nob_da_append(&objects, object_output);
  }
  if (!nob_procs_wait(procs)) {
    return 1;
  }

  format_files(&changed_files, &procs);

  if (!build_uacpi()) {
    return 1;
  }
  nob_da_append(&objects, UACPI_ARCHIVE);

  int rebuild_is_needed =
      nob_needs_rebuild(TARGET ".elf", objects.items, objects.count);
  if (rebuild_is_needed) {
    nob_da_append_many(&cmd, objects.items, objects.count);
    if (!nob_cmd_run(&cmd)) {
      return 1;
    }
  }
  nob_procs_wait(procs);

  const char *isodir_path = flag_ramdisk_iso ? "isodir_ramdisk" : "isodir";

  if (!create_iso_file(isodir_path, compress_flag)) {
    return 1;
  }

  return 0;
}
