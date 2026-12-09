// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <unistd.h>

int close_all_except(const int *keep, size_t count) {
  err_t err = sa_close_all_except(keep, count);
  RC_ERROR_TO_ERRNO(err);
}
