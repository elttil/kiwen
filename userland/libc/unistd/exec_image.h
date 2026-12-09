// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef EXEC_IMAGE_H
#define EXEC_IMAGE_H
#include <tb/sv.h>
#include <typedefs.h>

#define EXEC_MAX_SEGMENTS 16
// What a process dies with when its new image cannot be mapped after the
// old one is gone.
#define EXEC_TRAMPOLINE_EXIT_CODE 127

struct exec_run {
  u64 address;
  u64 length;
  u64 prot; // the union of its segments' p_flags, as PROT_*
};

struct exec_copy {
  u64 destination;
  u64 source;
  u64 length;
};

// Everything the trampoline needs, in the page it runs from.
struct exec_plan {
  u64 keep[3]; // this page, the new stack, the image copy
  u64 keep_length[3];
  u64 mmap_out;
  u64 allocator;
  u64 entry;
  u64 stack_pointer;
  u64 mounts;
  u64 mounts_length;
  u64 mxcsr;
  u64 run_count;
  u64 copy_count;
  struct exec_run runs[EXEC_MAX_SEGMENTS];
  struct exec_copy copies[EXEC_MAX_SEGMENTS];
};

// Validates the image and builds everything that does not need the old
// image gone, charged to `allocator`. Leaves the caller's buffer untouched.
err_t __exec_prepare(int allocator, const void *blob, size_t length,
                     const struct sv *args, u32 nargs, const struct sv *envs,
                     u32 nenvs, const void *mounts, u64 mounts_length,
                     struct exec_plan **out);
void __exec_abandon(struct exec_plan *plan);
__attribute__((noreturn)) void __exec_enter(struct exec_plan *plan);
#endif
