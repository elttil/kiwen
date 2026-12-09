// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef TEST_HARNESS_H
#define TEST_HARNESS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "report.h"

#ifdef __salsola__
#include <errno.h>
#include <error.h>
#endif

typedef void (*test_fn)(void);

struct test_case {
  const char *name;
  const char *file;
  int line;
  test_fn fn;
  uint32_t timeout_ms;
  uint32_t flags;
};

// Runs only under --stress.
#define TEST_STRESS_ONLY (1u << 0)
// Timing-sensitive: skipped under --stress, where contention is the point.
#define TEST_NO_STRESS (1u << 1)
// One instance even when --jobs asks for several.
#define TEST_SERIAL (1u << 2)
// Runs only when its full name is given as a filter: for a test known to
// take the whole machine down, which would stop every test after it.
#define TEST_EXPLICIT (1u << 3)

#define TEST_DEFAULT_TIMEOUT_MS 10000

#define TEST_CASE(id, timeout, test_flags)                                     \
  static void test_body_##id(void);                                            \
  static const struct test_case test_case_##id                                 \
      __attribute__((used, section("test_cases"), aligned(8))) = {             \
          #id, __FILE__, __LINE__, test_body_##id, (timeout), (test_flags)};   \
  static void test_body_##id(void)

#define TEST(id) TEST_CASE(id, 0, 0)
#define STRESS_TEST(id) TEST_CASE(id, 0, TEST_STRESS_ONLY)

void test_check_fail(const char *file, int line, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
__attribute__((noreturn)) void test_abort(void);
__attribute__((noreturn)) void test_skip(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));
void test_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// `key` should carry its unit: "roundtrip_ns", "throughput_kbps".
void test_metric(const char *key, int64_t value);

// Failed checks so far in this test.
uint32_t test_failures(void);

uint64_t test_now_ns(void);
// `normal` iterations, multiplied under --stress.
uint64_t test_scale(uint64_t normal);
bool test_stressing(void);
// Which of --jobs concurrent copies this is, from 0.
uint32_t test_instance(void);
// A deterministic per-run seed; printed at start so a run can be repeated.
uint64_t test_seed(void);
uint64_t test_rand(uint64_t *state);

#ifdef __salsola__
// -1 when /test/run did not pass one (standalone runs).
int test_system_info_od(void);
#endif

// Runs fn(arg) in a forked child that exits with its return value, or with
// TEST_CHILD_FAILED if a check failed in it. Returns the child's process od
// (a pid on the host); a failed fork aborts the test.
#define TEST_CHILD_FAILED 250
int test_spawn(int (*fn)(void *), void *arg);
// The child's exit code, or -1 if it outlived timeout_ms and was killed.
// Closes the process od either way. A child that failed a check fails the
// calling test too.
int test_wait(int process, uint64_t timeout_ms);

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      test_check_fail(__FILE__, __LINE__, "CHECK(%s)", #cond);                 \
    }                                                                          \
  } while (0)

#define CHECK_MSG(cond, ...)                                                   \
  do {                                                                         \
    if (!(cond)) {                                                             \
      test_check_fail(__FILE__, __LINE__, __VA_ARGS__);                        \
    }                                                                          \
  } while (0)

#define REQUIRE(cond)                                                          \
  do {                                                                         \
    if (!(cond)) {                                                             \
      test_check_fail(__FILE__, __LINE__, "REQUIRE(%s)", #cond);               \
      test_abort();                                                            \
    }                                                                          \
  } while (0)

#define TEST_CMP_(a, op, b, abort)                                             \
  do {                                                                         \
    long long test_a_ = (long long)(a), test_b_ = (long long)(b);              \
    if (!(test_a_ op test_b_)) {                                               \
      test_check_fail(__FILE__, __LINE__,                                      \
                      "%s %s %s: %lld (0x%llx) vs %lld (0x%llx)", #a, #op, #b, \
                      test_a_, (unsigned long long)test_a_, test_b_,           \
                      (unsigned long long)test_b_);                            \
      if (abort) {                                                             \
        test_abort();                                                          \
      }                                                                        \
    }                                                                          \
  } while (0)

#define CHECK_EQ(a, b) TEST_CMP_(a, ==, b, 0)
#define CHECK_NE(a, b) TEST_CMP_(a, !=, b, 0)
#define CHECK_LT(a, b) TEST_CMP_(a, <, b, 0)
#define CHECK_LE(a, b) TEST_CMP_(a, <=, b, 0)
#define CHECK_GT(a, b) TEST_CMP_(a, >, b, 0)
#define CHECK_GE(a, b) TEST_CMP_(a, >=, b, 0)
#define REQUIRE_EQ(a, b) TEST_CMP_(a, ==, b, 1)
#define REQUIRE_GE(a, b) TEST_CMP_(a, >=, b, 1)

#define CHECK_STR_EQ(a, b)                                                     \
  do {                                                                         \
    const char *test_sa_ = (a), *test_sb_ = (b);                               \
    if (!test_sa_ || !test_sb_ || 0 != strcmp(test_sa_, test_sb_)) {           \
      test_check_fail(__FILE__, __LINE__, "%s == %s: \"%s\" vs \"%s\"", #a,    \
                      #b, test_sa_ ? test_sa_ : "(null)",                      \
                      test_sb_ ? test_sb_ : "(null)");                         \
    }                                                                          \
  } while (0)

#define CHECK_MEM_EQ(a, b, n)                                                  \
  do {                                                                         \
    const unsigned char *test_ma_ = (const unsigned char *)(a);                \
    const unsigned char *test_mb_ = (const unsigned char *)(b);                \
    size_t test_n_ = (n);                                                      \
    for (size_t test_i_ = 0; test_i_ < test_n_; test_i_++) {                   \
      if (test_ma_[test_i_] != test_mb_[test_i_]) {                            \
        test_check_fail(__FILE__, __LINE__,                                    \
                        "%s == %s over %zu bytes: differ at %zu: %02x vs "     \
                        "%02x",                                                \
                        #a, #b, test_n_, test_i_, test_ma_[test_i_],           \
                        test_mb_[test_i_]);                                    \
        break;                                                                 \
      }                                                                        \
    }                                                                          \
  } while (0)

// For calls that return -1 and set errno.
#define CHECK_POSIX(expr)                                                      \
  ({                                                                           \
    long long test_r_ = (long long)(expr);                                     \
    if (-1 == test_r_) {                                                       \
      test_check_fail(__FILE__, __LINE__, "%s: %s (errno %d)", #expr,          \
                      strerror(errno), errno);                                 \
    }                                                                          \
    test_r_;                                                                   \
  })

#define REQUIRE_POSIX(expr)                                                    \
  ({                                                                           \
    long long test_r_ = (long long)(expr);                                     \
    if (-1 == test_r_) {                                                       \
      test_check_fail(__FILE__, __LINE__, "%s: %s (errno %d)", #expr,          \
                      strerror(errno), errno);                                 \
      test_abort();                                                            \
    }                                                                          \
    test_r_;                                                                   \
  })

#ifdef __salsola__
#define TEST_ERR_(expr, want, abort)                                           \
  do {                                                                         \
    err_t test_e_ = (expr), test_w_ = (want);                                  \
    if (test_e_ != test_w_) {                                                  \
      test_check_fail(__FILE__, __LINE__, "%s: got %s (%d), want %s (%d)",     \
                      #expr, error_name(test_e_), test_e_,                     \
                      error_name(test_w_), test_w_);                           \
      if (abort) {                                                             \
        test_abort();                                                          \
      }                                                                        \
    }                                                                          \
  } while (0)

#define CHECK_ERR(expr, want) TEST_ERR_(expr, want, 0)
#define REQUIRE_ERR(expr, want) TEST_ERR_(expr, want, 1)
#define CHECK_OK(expr) TEST_ERR_(expr, ERROR_SUCCESS, 0)
#define REQUIRE_OK(expr) TEST_ERR_(expr, ERROR_SUCCESS, 1)
#endif

#endif // TEST_HARNESS_H
