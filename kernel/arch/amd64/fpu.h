// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef FPU_H
#define FPU_H
#include <typedefs.h>

// FXSAVE/FXRSTOR #GP unless 16-byte aligned. CR4.OSXSAVE stays clear, so
// AVX takes #UD instead of losing YMM state that FXSAVE does not save.
#define FPU_STATE_SIZE 512
#define FPU_STATE_ALIGN 16

void fpu_init(void);
void fpu_state_reset(u8 *state);
void fpu_state_copy(u8 *state, const u8 *from);
void fpu_sanitize(u8 *state);

static inline void fpu_save(u8 *state) {
  __asm__ volatile("fxsave (%0)" : : "r"(state) : "memory");
}

static inline void fpu_restore(const u8 *state) {
  __asm__ volatile("fxrstor (%0)" : : "r"(state) : "memory");
}
#endif
