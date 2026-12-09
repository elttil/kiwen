// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

div_t div(int num, int den) {
  return (div_t){.quot = num / den, .rem = num % den};
}

ldiv_t ldiv(long num, long den) {
  return (ldiv_t){.quot = num / den, .rem = num % den};
}

lldiv_t lldiv(long long num, long long den) {
  return (lldiv_t){.quot = num / den, .rem = num % den};
}
