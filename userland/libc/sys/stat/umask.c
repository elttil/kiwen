// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <sys/stat.h>

static mode_t current_mask = 0;

// Nothing consults permission bits, so the mask is only remembered.
mode_t umask(mode_t mask) {
  mode_t old = current_mask;
  current_mask = mask & 0777;
  return old;
}
