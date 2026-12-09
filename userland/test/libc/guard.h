// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef LIBC_TEST_GUARD_H
#define LIBC_TEST_GUARD_H
#include <stddef.h>

// The last n bytes of a page whose successor is unmapped, so a read past
// them faults. n is at most 4096.
unsigned char *guard_tail(size_t n);
#endif
