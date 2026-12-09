// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdint.h>
#include <stdlib.h>

// Zero is srand(1)'s state, which is what rand() starts from unseeded.
uint64_t __INTERNAL_RNG_STATE;
void srand(unsigned int seed) {
  __INTERNAL_RNG_STATE = seed - 1;
}
