// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SIPHASH_H
#define SIPHASH_H
#include <typedefs.h>

#define SIPHASH_ROTL(x, b) (((x) << (b)) | ((x) >> (64 - (b))))

static inline void siphash_round(u64 v[4]) {
  v[0] += v[1];
  v[1] = SIPHASH_ROTL(v[1], 13);
  v[1] ^= v[0];
  v[0] = SIPHASH_ROTL(v[0], 32);
  v[2] += v[3];
  v[3] = SIPHASH_ROTL(v[3], 16);
  v[3] ^= v[2];
  v[0] += v[3];
  v[3] = SIPHASH_ROTL(v[3], 21);
  v[3] ^= v[0];
  v[2] += v[1];
  v[1] = SIPHASH_ROTL(v[1], 17);
  v[1] ^= v[2];
  v[2] = SIPHASH_ROTL(v[2], 32);
}
#endif
