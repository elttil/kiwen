// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <sys/mman.h>
#include <syscall.h>
#include <syscalls.h>
#include <unistd.h>

err_t sa_core_count(u64 *out) {
  return syscall(SYS_CORE_COUNT, (u64)out, 0, 0, 0, 0);
}

// What this process's allocator allows, not what the machine has.
static long allocator_frames(bool want_left) {
  u64 limit;
  u64 left;
  err_t e = sa_alloc_query(sa_default_allocator(), &limit, &left);
  if (ERROR_SUCCESS != e) {
    errno = error_to_errno(e);
    return -1;
  }
  return (long)(want_left ? left : limit);
}

long sysconf(int name) {
  u64 cores;
  err_t e;
  switch (name) {
  case _SC_PAGESIZE:
    return 4096;
  case _SC_CLK_TCK:
    return 100;
  case _SC_ARG_MAX:
    return 131072;
  case _SC_CHILD_MAX:
  case _SC_OPEN_MAX:
    return -1; // no fixed limit
  case _SC_PHYS_PAGES:
    return allocator_frames(false);
  case _SC_AVPHYS_PAGES:
    return allocator_frames(true);
  case _SC_NPROCESSORS_CONF:
  case _SC_NPROCESSORS_ONLN:
    if (ERROR_SUCCESS != (e = sa_core_count(&cores))) {
      errno = error_to_errno(e);
      return -1;
    }
    return (long)cores;
  case _SC_HOST_NAME_MAX:
    return 64;
  case _SC_LOGIN_NAME_MAX:
    return 32;
  case _SC_LINE_MAX:
    return 2048;
  case _SC_SYMLOOP_MAX:
    return 0;
  case _SC_TTY_NAME_MAX:
    return 32;
  case _SC_VERSION:
    return 200809L;
  default:
    errno = EINVAL;
    return -1;
  }
}
