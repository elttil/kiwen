// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arch/amd64/fpu.h>
#include <error.h>
#include <stdint.h>
#include <string.h>

// Not zeroes: a zero MXCSR unmasks every floating-point exception.
static u8 fpu_initial_state[FPU_STATE_SIZE]
    __attribute__((aligned(FPU_STATE_ALIGN)));

#define FXSAVE_MXCSR_OFFSET 24
#define FXSAVE_MXCSR_MASK_OFFSET 28

static u32 fpu_mxcsr_mask;

// Before the first task exists: every task's state starts as this template.
void fpu_init(void) {
  u32 mxcsr = 0x1F80;
  __asm__ volatile("fninit");
  __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
  fpu_save(fpu_initial_state);
  memcpy(&fpu_mxcsr_mask, fpu_initial_state + FXSAVE_MXCSR_MASK_OFFSET,
         sizeof(fpu_mxcsr_mask));
  // A zero MXCSR_MASK means the architectural default
  if (0 == fpu_mxcsr_mask) {
    fpu_mxcsr_mask = 0xFFBF;
  }
}

// fxrstor raises #GP, in ring 0, on an MXCSR bit outside MXCSR_MASK
void fpu_sanitize(u8 *state) {
  u32 mxcsr;
  memcpy(&mxcsr, state + FXSAVE_MXCSR_OFFSET, sizeof(mxcsr));
  mxcsr &= fpu_mxcsr_mask;
  memcpy(state + FXSAVE_MXCSR_OFFSET, &mxcsr, sizeof(mxcsr));
}

// struct task is kmalloc'd, so its alignment is asserted, not assumed.
void fpu_state_copy(u8 *state, const u8 *from) {
  sa_assert_check(0 == ((vaddr_t)state % FPU_STATE_ALIGN));
  memcpy(state, from, FPU_STATE_SIZE);
}

void fpu_state_reset(u8 *state) {
  fpu_state_copy(state, fpu_initial_state);
}
