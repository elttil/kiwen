// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <panic.h>

void sa_assert_failed(const char *kind, const char *expr, const char *file,
                      int line) {
  panic("%s failed: %s\n%s : %d", kind, expr, file, line);
}
