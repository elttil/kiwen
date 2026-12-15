// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef _COMPLEX_H
#define _COMPLEX_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef __cplusplus
#define complex _Complex
#define _Complex_I (__extension__ 1.0iF)
#define I _Complex_I

#define CMPLX(x, y) __builtin_complex((double)(x), (double)(y))
#define CMPLXF(x, y) __builtin_complex((float)(x), (float)(y))
#define CMPLXL(x, y) __builtin_complex((long double)(x), (long double)(y))

// Only the parts of a complex value; no complex math functions exist.
static __inline double creal(double _Complex z) {
  return __builtin_creal(z);
}
static __inline float crealf(float _Complex z) {
  return __builtin_crealf(z);
}
static __inline long double creall(long double _Complex z) {
  return __builtin_creall(z);
}
static __inline double cimag(double _Complex z) {
  return __builtin_cimag(z);
}
static __inline float cimagf(float _Complex z) {
  return __builtin_cimagf(z);
}
static __inline long double cimagl(long double _Complex z) {
  return __builtin_cimagl(z);
}
static __inline double _Complex conj(double _Complex z) {
  return __builtin_conj(z);
}
static __inline float _Complex conjf(float _Complex z) {
  return __builtin_conjf(z);
}
static __inline long double _Complex conjl(long double _Complex z) {
  return __builtin_conjl(z);
}
#endif
#ifdef __cplusplus
}
#endif
#endif // _COMPLEX_H
