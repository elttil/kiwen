// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <alloc.h>
#include <arch/amd64/fpu.h>
#include <atomic.h>
#include <elf.h>
#include <kmalloc.h>
#include <mmu.h>
#include <object.h>
#include <sys/mman.h>
#include <task.h>

// No guard page: an overflow lands on whatever is mapped below. Servers keep
// their 32KB struct fs_request static for this reason.
#define TASK_USER_STACK_SIZE 0x100000

__attribute__((noreturn)) void jump_usermode(void *ring3_entry, void *stack,
                                             void *mounts, u64 mounts_length);

// setup_stack()'s alignment fixup at its worst, plus argc, argv and envp.
#define STACK_TAIL_BYTES (0xF * 2 + 0xF + 4 * sizeof(u64))

// Must bound everything setup_stack() writes below the stack top.
static WARN_UNUSED err_t stack_bytes_required(struct sv *args, u32 num_of_args,
                                              struct sv *envs, u32 num_of_envs,
                                              u64 mounts_length, u64 *out) {
  u64 total = STACK_TAIL_BYTES;
  if (__builtin_add_overflow(total, mounts_length, &total)) {
    return ERROR_INVALID_ARGUMENT;
  }
  // One NUL per string, and one extra NULL entry per pointer array.
  if (__builtin_add_overflow(
          total, ((u64)num_of_args + num_of_envs + 2) * sizeof(char *),
          &total)) {
    return ERROR_INVALID_ARGUMENT;
  }
  for (u32 i = 0; i < num_of_args; i++) {
    if (__builtin_add_overflow(total, sv_length(args[i]) + 1, &total)) {
      return ERROR_INVALID_ARGUMENT;
    }
  }
  for (u32 i = 0; i < num_of_envs; i++) {
    if (__builtin_add_overflow(total, sv_length(envs[i]) + 1, &total)) {
      return ERROR_INVALID_ARGUMENT;
    }
  }
  *out = total;
  return ERROR_SUCCESS;
}

// Unbounded; stack_bytes_required() keeps it inside the mapping.
static vaddr_t add_to_stack(vaddr_t top, struct sv *args, u32 num_of_args) {
  u64 strings_bytes = 0;
  for (u32 i = 0; i < num_of_args; i++) {
    strings_bytes += sv_length(args[i]) + 1;
  }
  char **argv =
      (char **)(top - strings_bytes - ((u64)num_of_args + 1) * sizeof(char *));

  vaddr_t ptr = top;
  for (u32 i = 0; i < num_of_args; i++) {
    size_t l = sv_length(args[i]);
    ptr -= l + 1;
    memcpy((void *)ptr, sv_buffer(args[i]), l);
    ((char *)ptr)[l] = '\0';
    argv[i] = (char *)ptr;
  }
  argv[num_of_args] = NULL;
  return (vaddr_t)argv;
}

WARN_UNUSED static err_t setup_stack(struct object *alloc, u64 stack_length,
                                     u64 stack_needed, struct sv *args,
                                     u32 num_of_args, struct sv *envs,
                                     u32 num_of_envs, const void *mounts,
                                     u64 mounts_length, void **mounts_out,
                                     void **result) {
  void *stack_pointer;
  TRY(task_mmap_from(alloc, NULL, stack_length, PROT_READ | PROT_WRITE,
                     MAP_STACK | MAP_ANONYMOUS | MAP_PRIVATE, -1, 0,
                     ubuf_kernel(&stack_pointer, sizeof(stack_pointer))));
  stack_pointer = (void *)((vaddr_t)stack_pointer + stack_length);
  // Backed first: a refused fault during ring 0's writes below is a panic.
  u64 written = align_up_int(stack_needed, PAGE_SIZE);
  TRY(mmu_commit_user_range((void *)((vaddr_t)stack_pointer - written),
                            written));

  vaddr_t ptr = (vaddr_t)stack_pointer;

  ptr = add_to_stack(ptr, envs, num_of_envs);
  u64 envp_pointer = ptr;

  ptr = add_to_stack(ptr, args, num_of_args);
  u64 argv_pointer = ptr;

  if (mounts && mounts_length > 0) {
    ptr -= mounts_length;
    memcpy((void *)ptr, mounts, mounts_length);
  }
  *mounts_out = (mounts && mounts_length > 0) ? (void *)ptr : NULL;

  // The alignment fixup STACK_TAIL_BYTES allows for.
  ptr -= 0xF * 2;
  ptr &= ~(vaddr_t)0xF;

  ptr -= 0x8;
  ptr -= sizeof(char **);
  *(char ***)ptr = (char **)envp_pointer;

  char *s = (char *)argv_pointer;
  ptr -= sizeof(char **);
  *(char ***)ptr = (char **)s;

  ptr -= sizeof(u64);
  *(int *)ptr = (int)num_of_args;

  *result = (void *)ptr;
  return ERROR_SUCCESS;
}

// No I/O: `blob` holds the whole ELF. Frees nothing, so the caller releases
// its inputs before exec_enter().
static WARN_UNUSED err_t exec_load(const void *blob, size_t length,
                                   struct sv name, struct sv *args,
                                   u32 num_of_args, struct sv *envs,
                                   u32 num_of_envs, const void *mounts,
                                   u64 mounts_length, struct object *alloc,
                                   void **entry, void **stack,
                                   void **mounts_out) {
  u64 image_bytes = 0;
  size_t base;
  TRY(elf_parse_memory(blob, length, &image_bytes, &base));

  // Admission check only: elf_load_memory() charges each PT_LOAD after
  // task_delete_maps(), when a refusal has nothing left to return into.
  TRY(alloc_charge_virtual(alloc, image_bytes));
  alloc_credit_virtual(alloc, image_bytes);

  // Not in setup_stack(): after task_delete_maps() an error cannot return.
  u64 stack_needed;
  TRY(stack_bytes_required(args, num_of_args, envs, num_of_envs, mounts_length,
                           &stack_needed));
  if (stack_needed > TASK_USER_STACK_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }

  TRY(task_set_name(name, alloc));

  struct task *task = get_current_task();
  task_delete_maps(task->process);

  // Handlers belong to the old image; pending signals stay with the task.
  task->process->signal_dispatch = 0;
  atomic_store_u32(&task->process->signal_handled, 0);
  task->signal_blocked = 0;

  void *program_end;
  TRY(elf_load_memory(blob, length, &program_end, entry, base, alloc));
  return setup_stack(alloc, TASK_USER_STACK_SIZE, stack_needed, args,
                     num_of_args, envs, num_of_envs, mounts, mounts_length,
                     mounts_out, stack);
}

__attribute__((noreturn)) static void
exec_enter(void *entry, void *stack, void *mounts, u64 mounts_length) {
  // The live registers too: nothing restores them before ring 3.
  struct task *task = get_current_task();
  fpu_state_reset(task->fpu_state);
  fpu_restore(task->fpu_state);
  jump_usermode(entry, stack, mounts, mounts_length);
}

// Starts init from the boot blob; no syscall reaches this.
WARN_UNUSED err_t task_exec_mem(const void *addr, size_t length,
                                struct sv *args, u32 num_of_args,
                                struct sv *envs, u32 num_of_envs, void *mounts,
                                u64 mounts_length, struct object *alloc) {
  void *entry = NULL, *stack = NULL, *mounts_out = NULL;
  err_t err = ERROR_NO_MEMORY;
  void *blob = kmalloc_from(alloc, length);
  if (blob) {
    memcpy(blob, addr, length);
    struct sv name = (num_of_args > 0) ? args[0] : C_TO_SV("<exec_mem>");
    err = exec_load(blob, length, name, args, num_of_args, envs, num_of_envs,
                    mounts, mounts_length, alloc, &entry, &stack, &mounts_out);
    kfree(blob);
  }
  sv_array_free(args, num_of_args);
  sv_array_free(envs, num_of_envs);
  kfree(mounts);
  if (ERROR_SUCCESS != err) {
    return err;
  }
  exec_enter(entry, stack, mounts_out, mounts_length);
}
