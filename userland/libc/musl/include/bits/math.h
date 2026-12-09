#ifndef _BITS_MATH_H
#define _BITS_MATH_H
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4

int __fpclassify(double);
int __fpclassifyf(float);
int __fpclassifyl(long double);

static __inline unsigned __FLOAT_BITS(float __f) {
  union {
    float __f;
    unsigned __i;
  } __u;
  __u.__f = __f;
  return __u.__i;
}
static __inline unsigned long long __DOUBLE_BITS(double __f) {
  union {
    double __f;
    unsigned long long __i;
  } __u;
  __u.__f = __f;
  return __u.__i;
}

#define fpclassify(x)                                                          \
  (sizeof(x) == sizeof(float)    ? __fpclassifyf(x)                            \
   : sizeof(x) == sizeof(double) ? __fpclassify(x)                             \
                                 : __fpclassifyl(x))

#define isinf(x)                                                               \
  (sizeof(x) == sizeof(float) ? (__FLOAT_BITS(x) & 0x7fffffff) == 0x7f800000   \
   : sizeof(x) == sizeof(double)                                               \
       ? (__DOUBLE_BITS(x) & -1ULL >> 1) == 0x7ffULL << 52                     \
       : __fpclassifyl(x) == FP_INFINITE)

#define isnan(x)                                                               \
  (sizeof(x) == sizeof(float) ? (__FLOAT_BITS(x) & 0x7fffffff) > 0x7f800000    \
   : sizeof(x) == sizeof(double)                                               \
       ? (__DOUBLE_BITS(x) & -1ULL >> 1) > 0x7ffULL << 52                      \
       : __fpclassifyl(x) == FP_NAN)

#define isnormal(x)                                                            \
  (sizeof(x) == sizeof(float)                                                  \
       ? ((__FLOAT_BITS(x) + 0x00800000) & 0x7fffffff) >= 0x01000000           \
   : sizeof(x) == sizeof(double)                                               \
       ? ((__DOUBLE_BITS(x) + (1ULL << 52)) & -1ULL >> 1) >= 1ULL << 53        \
       : __fpclassifyl(x) == FP_NORMAL)

int __signbit(double);
int __signbitf(float);
int __signbitl(long double);

#define signbit(x)                                                             \
  (sizeof(x) == sizeof(float)    ? (int)(__FLOAT_BITS(x) >> 31)                \
   : sizeof(x) == sizeof(double) ? (int)(__DOUBLE_BITS(x) >> 63)               \
                                 : __signbitl(x))

#define isunordered(x, y) (isnan((x)) ? ((void)(y), 1) : isnan((y)))
#define isgreater(x, y) ((x) > (y))
#define isgreaterequal(x, y) ((x) >= (y))
#define isless(x, y) ((x) < (y))
#define islessequal(x, y) ((x) <= (y))
#define islessgreater(x, y) ((x) < (y) || (x) > (y))

#define isfinite(x)                                                            \
  (sizeof(x) == sizeof(float) ? (__FLOAT_BITS(x) & 0x7fffffff) < 0x7f800000    \
   : sizeof(x) == sizeof(double)                                               \
       ? (__DOUBLE_BITS(x) & -1ULL >> 1) < 0x7ffULL << 52                      \
       : __fpclassifyl(x) > FP_INFINITE)
#endif
