// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <inttypes.h>

intmax_t imaxabs(intmax_t a) {
  return (a < 0) ? -a : a;
}
