// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef CSPRNG_H
#define CSPRNG_H
#include <error.h>
#include <stdbool.h>
#include <sv.h>
#include <typedefs.h>

struct csprng_state {
  u32 block[16];
  u64 generation;
};

struct csprng_fast_pool {
  u64 pool[4];
  u64 events;
  u64 last_fold_ms;
};

void csprng_init(void);
void csprng_state_derive(struct csprng_state *state);
void csprng_get_random(struct csprng_state *state, void *buffer, u64 len);
u64 csprng_get_uniform(struct csprng_state *state, u64 upperbound);
void csprng_core_get_random(void *buffer, u64 len);
u64 csprng_core_get_uniform(u64 upperbound);
void csprng_add_entropy(const void *buffer, u64 size);
void csprng_add_entropy_fast(const void *buffer, u64 size);
void csprng_add_interrupt_entropy(u64 vector, u64 rip, bool credit);
void csprng_core_tick(void);
WARN_UNUSED bool csprng_add_random_device(struct sv filename);
#endif // CSPRNG_H
