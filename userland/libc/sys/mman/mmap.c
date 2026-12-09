// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <mount_table.h>
#include <string.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>


err_t sa_mmap_from(int allocator, void *addr, size_t length, int prot,
                   int flags, int od, size_t offset, void **out) {
  return syscall_long(SYS_MMAP, (u64)addr, length, prot, flags, od, offset,
                      (u64)out, allocator, 0, 0);
}

static int g_default_allocator = SA_NO_ALLOCATOR;

int sa_default_allocator(void) {
  return g_default_allocator;
}

void __default_allocator_replace(int old_od, int new_od) {
  if (g_default_allocator == old_od) {
    g_default_allocator = new_od;
  }
}

// Matched exactly, not by mount_table_resolve(): its longest-prefix match
// would hand back a "/" mount as the allocator.
void sa_adopt_default_allocator(void) {
  g_default_allocator = SA_NO_ALLOCATOR;
  for (size_t i = 0; i < mount_table_count(); i++) {
    const struct mount_entry *e = mount_table_entry_at(i);
    if (e && 0 == strcmp(e->prefix, "/mem/self")) {
      g_default_allocator = e->fd;
      return;
    }
  }
}

err_t sa_alloc_mint(int parent, u64 tier, u64 virtual_limit, u64 resident_limit,
                    int *out_od) {
  return syscall(SYS_ALLOC_MINT, parent, tier, virtual_limit, resident_limit,
                 (u64)out_od);
}

err_t sa_alloc_reduce(int allocator, u64 virtual_limit, u64 resident_limit) {
  return syscall(SYS_ALLOC_REDUCE, allocator, virtual_limit, resident_limit, 0,
                 0);
}

err_t sa_mmap(void *addr, size_t length, int prot, int flags, int od,
              size_t offset, void **out) {
  return sa_mmap_from(g_default_allocator, addr, length, prot, flags, od,
                      offset, out);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd,
           size_t offset) {
  void *out;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_mmap(addr, length, prot, flags, fd, offset, &out))) {
    errno = error_to_errno(e);
    return MAP_FAILED;
  }
  return out;
}
