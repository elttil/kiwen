// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <tb/sv.h>
#include <sys/mman.h>
#include <unistd.h>

#include "exec_image.h"

err_t sa_exec_shm(int shm, size_t length, struct sv *args, u32 number_of_args,
                  struct sv *envs, u32 number_of_envs, const void *mounts,
                  u64 mounts_length) {
  return sa_exec_shm_from(sa_default_allocator(), shm, length, args,
                          number_of_args, envs, number_of_envs, mounts,
                          mounts_length);
}

err_t sa_exec_shm_from(int allocator, int shm, size_t length, struct sv *args,
                       u32 number_of_args, struct sv *envs, u32 number_of_envs,
                       const void *mounts, u64 mounts_length) {
  void *view;
  struct exec_plan *plan = NULL;
  err_t e;
  if (ERROR_SUCCESS == (e = sa_mmap_from(allocator, NULL, length, PROT_READ,
                                         MAP_SHARED, shm, 0, &view))) {
    e = __exec_prepare(allocator, view, length, args, number_of_args, envs,
                       number_of_envs, mounts, mounts_length, &plan);
    UNUSED(sa_munmap(view, length));
  }
  UNUSED(sa_close(shm));
  if (ERROR_SUCCESS != e) {
    return e;
  }
  __exec_enter(plan);
}
