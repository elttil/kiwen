// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

err_t sa_munmap(void *addr, size_t length) {
  return syscall(SYS_MUNMAP, (u64)addr, length, 0, 0, 0);
}

err_t sa_munmap_all_except(void *const *keep, u64 count) {
  return syscall(SYS_MUNMAP_ALL_EXCEPT, (u64)keep, count, 0, 0, 0);
}

int munmap(void *addr, size_t length) {
  RC_ERROR_TO_ERRNO(sa_munmap(addr, length));
}

err_t sa_mprotect(void *addr, size_t length, int prot) {
  return syscall(SYS_MPROTECT, (u64)addr, length, (u64)prot, 0, 0);
}

int mprotect(void *addr, size_t length, int prot) {
  RC_ERROR_TO_ERRNO(sa_mprotect(addr, length, prot));
}
