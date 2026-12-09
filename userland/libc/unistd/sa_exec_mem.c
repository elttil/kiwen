// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <tb/sv.h>
#include <sys/mman.h>
#include <unistd.h>

#include "exec_image.h"

err_t sa_exec_mem(const void *addr, size_t length, struct sv *args,
                  u32 number_of_args, struct sv *envs, u32 number_of_envs,
                  const void *mounts, u64 mounts_length) {
  return sa_exec_mem_from(sa_default_allocator(), addr, length, args,
                          number_of_args, envs, number_of_envs, mounts,
                          mounts_length);
}

err_t sa_exec_mem_from(int allocator, const void *addr, size_t length,
                       struct sv *args, u32 number_of_args, struct sv *envs,
                       u32 number_of_envs, const void *mounts,
                       u64 mounts_length) {
  struct exec_plan *plan;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = __exec_prepare(allocator, addr, length, args, number_of_args, envs,
                          number_of_envs, mounts, mounts_length, &plan))) {
    return e;
  }
  __exec_enter(plan);
}
