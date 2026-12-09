// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <syscall.h>
#include <syscalls.h>
#include <sys/mman.h>
#include <sys/shm.h>

err_t sa_shm_create(u64 length, int *out_od) {
  return sa_shm_create_from(sa_default_allocator(), length, out_od);
}

err_t sa_shm_create_from(int allocator, u64 length, int *out_od) {
  // allocator rather than a 0 pad: od 0 is a real od, so a pad there would
  // be read as "charge this to whatever is open on 0".
  return syscall(SYS_SHM_CREATE, length, (u64)out_od, allocator, 0, 0);
}
