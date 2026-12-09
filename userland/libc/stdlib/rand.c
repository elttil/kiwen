// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdint.h>
#include <stdlib.h>

extern uint64_t __INTERNAL_RNG_STATE;
int rand(void) {
  __INTERNAL_RNG_STATE = 6364136223846793005ULL * __INTERNAL_RNG_STATE + 1;
  return (int)(__INTERNAL_RNG_STATE >> 33);
}
