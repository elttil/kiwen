// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#ifndef ASSERT_H
#define ASSERT_H
#ifdef __cplusplus
extern "C" {
#endif

void sa_assert_failed(const char *kind, const char *expr, const char *file,
                      int line) __attribute__((noreturn, cold));

// assert() for a call that returns -1 and sets errno; reports errno too.
#define assert_errno(expr)                                                     \
  {                                                                            \
    if (-1 == (expr)) {                                                        \
      aFailedErrno(#expr, __FILE__, __LINE__);                                 \
    }                                                                          \
  }
void aFailedErrno(const char *expr, const char *f, int l);

// C11 requires the lowercase spelling as a macro for _Static_assert.
#ifndef __cplusplus
#define static_assert _Static_assert
#endif
#ifdef __cplusplus
}
#endif
#endif

// Outside the guard: C has assert follow NDEBUG at each inclusion.
#undef assert
#ifdef NDEBUG
#define assert(expr) ((void)0)
#else
#define assert(expr)                                                           \
  ((expr) ? (void)0 : sa_assert_failed("assert", #expr, __FILE__, __LINE__))
#endif
