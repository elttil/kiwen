// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <sys/mman.h>

#include "guard.h"
#include "harness.h"

#define GUARD_PAGE_SIZE 4096

unsigned char *guard_tail(size_t n) {
  static unsigned char *page;
  REQUIRE(n <= GUARD_PAGE_SIZE);
  if (!page) {
    unsigned char *p = mmap(NULL, 2 * GUARD_PAGE_SIZE, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(MAP_FAILED != p && NULL != p);
    REQUIRE_POSIX(munmap(p + GUARD_PAGE_SIZE, GUARD_PAGE_SIZE));
    page = p;
  }
  return page + GUARD_PAGE_SIZE - n;
}
