// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>

static __thread int errno_value;

int *__errno_location(void) {
  return &errno_value;
}
