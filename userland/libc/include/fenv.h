// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef FENV_H
#define FENV_H
#ifdef __cplusplus
extern "C" {
#endif

// Floating-point environment, backed by MXCSR. Written for this libc
// rather than taken from anywhere: the SSE control/status register
// holds both the rounding mode and the exception flags, so every
// function here is a couple of instructions.
//
// Covers the SSE unit only. x87 has its own control and status words,
// so long-double operations do not raise or observe these flags. The
// only consumers are musl's math sources, which use this to avoid
// raising a spurious FE_INEXACT (nearbyint) and to read the rounding
// mode (fmal) - both of which concern double/float work.

// MXCSR exception flag bits.
#define FE_INVALID 0x01
#define FE_DENORMAL 0x02
#define FE_DIVBYZERO 0x04
#define FE_OVERFLOW 0x08
#define FE_UNDERFLOW 0x10
#define FE_INEXACT 0x20
#define FE_ALL_EXCEPT 0x3F

// MXCSR rounding-control field, bits 13-14.
#define FE_TONEAREST 0x0000
#define FE_DOWNWARD 0x2000
#define FE_UPWARD 0x4000
#define FE_TOWARDZERO 0x6000
#define FE_ROUND_MASK 0x6000

typedef unsigned int fexcept_t;
typedef unsigned int fenv_t;

#define FE_DFL_ENV ((const fenv_t *)-1)

static __inline unsigned int __mxcsr_get(void) {
  unsigned int v;
  __asm__ __volatile__("stmxcsr %0" : "=m"(v));
  return v;
}

static __inline void __mxcsr_set(unsigned int v) {
  __asm__ __volatile__("ldmxcsr %0" : : "m"(v));
}

static __inline int feclearexcept(int mask) {
  __mxcsr_set(__mxcsr_get() & ~(unsigned int)(mask & FE_ALL_EXCEPT));
  return 0;
}

static __inline int feraiseexcept(int mask) {
  __mxcsr_set(__mxcsr_get() | (unsigned int)(mask & FE_ALL_EXCEPT));
  return 0;
}

static __inline int fetestexcept(int mask) {
  return (int)(__mxcsr_get() & (unsigned int)(mask & FE_ALL_EXCEPT));
}

static __inline int fegetround(void) {
  return (int)(__mxcsr_get() & FE_ROUND_MASK);
}

static __inline int fesetround(int mode) {
  if (mode & ~FE_ROUND_MASK) {
    return -1;
  }
  __mxcsr_set((__mxcsr_get() & ~(unsigned int)FE_ROUND_MASK) |
              (unsigned int)mode);
  return 0;
}

static __inline int fegetenv(fenv_t *env) {
  *env = __mxcsr_get();
  return 0;
}

static __inline int fesetenv(const fenv_t *env) {
  // The reset default: round to nearest, every exception masked.
  __mxcsr_set((FE_DFL_ENV == env) ? 0x1F80u : *env);
  return 0;
}

static __inline int feholdexcept(fenv_t *env) {
  *env = __mxcsr_get();
  feclearexcept(FE_ALL_EXCEPT);
  return 0;
}

static __inline int feupdateenv(const fenv_t *env) {
  int pending = fetestexcept(FE_ALL_EXCEPT);
  fesetenv(env);
  feraiseexcept(pending);
  return 0;
}


static __inline int fegetexceptflag(fexcept_t *out, int mask) {
  *out = (fexcept_t)fetestexcept(mask);
  return 0;
}

static __inline int fesetexceptflag(const fexcept_t *in, int mask) {
  feclearexcept(mask);
  feraiseexcept((int)*in & mask);
  return 0;
}

#ifdef __cplusplus
}
#endif
#endif // FENV_H
