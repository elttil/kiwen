// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "harness.h"

struct int_case {
  const char *s;
  int base;
  long long want;
  int end;
  int err;
};

TEST(strtol_bases_prefixes_and_endptr) {
  static const struct int_case cases[] = {
      {"123", 10, 123, 3, 0},
      {"  -42x", 10, -42, 5, 0},
      {"+7", 10, 7, 2, 0},
      {"\t\n\v\f\r 5", 10, 5, 7, 0},
      {"0x1A", 16, 26, 4, 0},
      {"0x1A", 0, 26, 4, 0},
      {"0X1a", 0, 26, 4, 0},
      {"1A", 16, 26, 2, 0},
      {"-0x10", 16, -16, 5, 0},
      {"017", 0, 15, 3, 0},
      {"017", 10, 17, 3, 0},
      {"08", 0, 0, 1, 0},
      {"0", 0, 0, 1, 0},
      {"101", 2, 5, 3, 0},
      {"12", 2, 1, 1, 0},
      {"777", 8, 511, 3, 0},
      {"zz", 36, 1295, 2, 0},
      {"Zz!", 36, 1295, 2, 0},
      {"0x", 16, 0, 1, 0},
      {"0xg", 0, 0, 1, 0},
      {"0x", 0, 0, 1, 0},
      {"", 10, 0, 0, 0},
      {"   ", 10, 0, 0, 0},
      {"+", 10, 0, 0, 0},
      {"-", 0, 0, 0, 0},
      {"x", 10, 0, 0, 0},
      {"- 5", 10, 0, 0, 0},
      {"\xa0"
       "5",
       10, 0, 0, 0},
      {"9223372036854775807", 10, LLONG_MAX, 19, 0},
      {"9223372036854775808", 10, LLONG_MAX, 19, ERANGE},
      {"-9223372036854775808", 10, LLONG_MIN, 20, 0},
      {"-9223372036854775809", 10, LLONG_MIN, 20, ERANGE},
      {"99999999999999999999999abc", 10, LLONG_MAX, 23, ERANGE},
      {"-99999999999999999999999", 0, LLONG_MIN, 24, ERANGE},
      {"0x8000000000000000", 16, LLONG_MAX, 18, ERANGE},
      {"-0x8000000000000000", 0, LLONG_MIN, 19, 0},
      {"0x7fffffffffffffff", 0, LLONG_MAX, 18, 0},
      {"1y2p0ij32e8e7", 36, LLONG_MAX, 13, 0},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    const struct int_case *c = &cases[i];
    char *end;
    errno = 0;
    long got = strtol(c->s, &end, c->base);
    int err = errno;
    CHECK_MSG(got == c->want && end - c->s == c->end && err == c->err,
              "strtol(\"%s\", %d): %ld end %td errno %d, want %lld end %d "
              "errno %d",
              c->s, c->base, got, end - c->s, err, c->want, c->end, c->err);
    errno = 0;
    long long got_ll = strtoll(c->s, &end, c->base);
    err = errno;
    CHECK_MSG(got_ll == c->want && end - c->s == c->end && err == c->err,
              "strtoll(\"%s\", %d): %lld end %td errno %d", c->s, c->base,
              got_ll, end - c->s, err);
  }
  CHECK_EQ(strtol("10", NULL, 1), 0);
  CHECK_EQ(strtol("10", NULL, 37), 0);
}

struct uint_case {
  const char *s;
  int base;
  unsigned long long want;
  int end;
  int err;
};

TEST(strtoul_negation_and_overflow) {
  static const struct uint_case cases[] = {
      {"18446744073709551615", 10, ULLONG_MAX, 20, 0},
      {"18446744073709551616", 10, ULLONG_MAX, 20, ERANGE},
      {"184467440737095516150x", 10, ULLONG_MAX, 21, ERANGE},
      {"-1", 10, ULLONG_MAX, 2, 0},
      {"-18446744073709551615", 10, 1, 21, 0},
      {"-18446744073709551616", 10, ULLONG_MAX, 21, ERANGE},
      {"  0xffffffffffffffff", 0, ULLONG_MAX, 20, 0},
      {"0x10000000000000000", 0, ULLONG_MAX, 19, ERANGE},
      {"1111111111111111111111111111111111111111111111111111111111111111", 2,
       ULLONG_MAX, 64, 0},
      {"3w5e11264sgsf", 36, ULLONG_MAX, 13, 0},
      {"3w5e11264sgsg", 36, ULLONG_MAX, 13, ERANGE},
      {"+0", 0, 0, 2, 0},
      {"", 10, 0, 0, 0},
      {" -", 10, 0, 0, 0},
      {"z", 10, 0, 0, 0},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    const struct uint_case *c = &cases[i];
    char *end;
    errno = 0;
    unsigned long got = strtoul(c->s, &end, c->base);
    int err = errno;
    CHECK_MSG(got == c->want && end - c->s == c->end && err == c->err,
              "strtoul(\"%s\", %d): %lu end %td errno %d, want %llu end %d "
              "errno %d",
              c->s, c->base, got, end - c->s, err, c->want, c->end, c->err);
    errno = 0;
    unsigned long long got_ll = strtoull(c->s, &end, c->base);
    err = errno;
    CHECK_MSG(got_ll == c->want && end - c->s == c->end && err == c->err,
              "strtoull(\"%s\", %d): %llu end %td errno %d", c->s, c->base,
              got_ll, end - c->s, err);
  }
}

TEST(atoi_atol_atoll) {
  CHECK_EQ(atoi("42"), 42);
  CHECK_EQ(atoi("  -17abc"), -17);
  CHECK_EQ(atoi(""), 0);
  CHECK_EQ(atoi("+0"), 0);
  CHECK_EQ(atoi("2147483647"), INT_MAX);
  CHECK_EQ(atoi("-2147483648"), INT_MIN);
  CHECK_EQ(atol("123456789012"), 123456789012L);
  CHECK_EQ(atoll("-9223372036854775807"), -LLONG_MAX);
  CHECK_EQ(atoi("010"), 10);
  CHECK_EQ(atoi("0x10"), 0);
}

static bool same_double(double a, double b) {
  return 0 == memcmp(&a, &b, sizeof(a));
}

TEST(strtod_forms_endptr_and_range) {
  static const struct {
    const char *s;
    double want;
    int end;
  } cases[] = {
      {"1.5", 1.5, 3},
      {"  -0.25e2x", -25.0, 9},
      {"0x1p-3", 0.125, 6},
      {"0x1.8p1", 3.0, 7},
      {"0X.8", 0.5, 4},
      {".5", 0.5, 2},
      {"5.", 5.0, 2},
      {"1e", 1.0, 1},
      {"1e+", 1.0, 1},
      {"1e+x", 1.0, 1},
      {"2E-2", 0.02, 4},
      {"0.1", 0.1, 3},
      {"123456789012345678901234567890", 123456789012345678901234567890.0, 30},
      {"2.2250738585072014e-308", DBL_MIN, 23},
      {"1.7976931348623157e308", DBL_MAX, 22},
      {"0.000000000000000000000000000001", 1e-30, 32},
      {"3.14159265358979323846264338327950288", 3.141592653589793, 37},
      {"9007199254740993", 9007199254740992.0, 16},
      {"1e23", 1e23, 4},
      {"-0", -0.0, 2},
      {"inf", (double)INFINITY, 3},
      {"-Infinity", -(double)INFINITY, 9},
      {"INFx", (double)INFINITY, 3},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    char *end;
    errno = 0;
    double got = strtod(cases[i].s, &end);
    CHECK_MSG(same_double(got, cases[i].want) &&
                  end - cases[i].s == cases[i].end && 0 == errno,
              "strtod(\"%s\"): %a end %td errno %d, want %a end %d", cases[i].s,
              got, end - cases[i].s, errno, cases[i].want, cases[i].end);
  }

  char *end;
  const char *s = "nan(123)z";
  CHECK(isnan(strtod(s, &end)));
  CHECK(end == s + 8);
  s = "nan";
  CHECK(isnan(strtod(s, &end)));
  CHECK(end == s + 3);
  const char *none[] = {"", ".", "e5", "-", "x1", " .e1"};
  for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
    double got = strtod(none[i], &end);
    CHECK_MSG(0.0 == got && end == none[i], "strtod(\"%s\"): %a end %td",
              none[i], got, end - none[i]);
  }

  errno = 0;
  CHECK(HUGE_VAL == strtod("1e400", NULL));
  CHECK_EQ(errno, ERANGE);
  errno = 0;
  CHECK(-HUGE_VAL == strtod("-1e400", NULL));
  CHECK_EQ(errno, ERANGE);
  CHECK(same_double(strtod("4.9406564584124654e-324", NULL),
                    4.9406564584124654e-324));
  CHECK(same_double(strtod("-2.5e-320", NULL), -2.5e-320));
  errno = 0;
  double tiny = strtod("1e-400", NULL);
  CHECK(tiny >= 0.0 && tiny <= DBL_MIN);
  CHECK_EQ(errno, ERANGE);

  CHECK(1.5f == strtof("1.5", NULL));
  CHECK(0.1f == strtof("0.1", NULL));
  CHECK(2.5 == atof("2.5xyz"));
}

TEST(abs_and_div_truncate_toward_zero) {
  CHECK_EQ(abs(-5), 5);
  CHECK_EQ(abs(INT_MIN + 1), INT_MAX);
  CHECK_EQ(labs(LONG_MIN + 1), LONG_MAX);
  CHECK_EQ(llabs(-LLONG_MAX), LLONG_MAX);
  div_t d = div(7, 2);
  CHECK_EQ(d.quot, 3);
  CHECK_EQ(d.rem, 1);
  d = div(-7, 2);
  CHECK_EQ(d.quot, -3);
  CHECK_EQ(d.rem, -1);
  d = div(7, -2);
  CHECK_EQ(d.quot, -3);
  CHECK_EQ(d.rem, 1);
  ldiv_t l = ldiv(-LONG_MAX, 10);
  CHECK_EQ(l.quot, -LONG_MAX / 10);
  CHECK_EQ(l.rem, -7);
  lldiv_t ll = lldiv(LLONG_MIN, 3);
  CHECK_EQ(ll.quot, LLONG_MIN / 3);
  CHECK_EQ(ll.rem, -2);
}

static size_t sort_width;
static uint64_t compares;

static int cmp_bytes(const void *a, const void *b) {
  compares++;
  return memcmp(a, b, sort_width);
}

static int cmp_int(const void *a, const void *b) {
  compares++;
  int x = *(const int *)a, y = *(const int *)b;
  return (x > y) - (x < y);
}

static int cmp_u64(const void *a, const void *b) {
  compares++;
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static int cmp_uchar(const void *a, const void *b) {
  compares++;
  return *(const unsigned char *)a - *(const unsigned char *)b;
}

// A plain merge sort: elements equal under every comparator here are
// byte-identical, so any correct sort produces exactly this.
static void ref_sort(unsigned char *base, unsigned char *tmp, size_t n,
                     size_t w, int (*cmp)(const void *, const void *)) {
  if (n < 2) {
    return;
  }
  size_t h = n / 2;
  ref_sort(base, tmp, h, w, cmp);
  ref_sort(base + h * w, tmp, n - h, w, cmp);
  size_t i = 0, j = h, k = 0;
  while (i < h || j < n) {
    bool left = j >= n || (i < h && cmp(base + i * w, base + j * w) <= 0);
    unsigned char *src = base + (left ? i++ : j++) * w;
    for (size_t b = 0; b < w; b++) {
      tmp[k * w + b] = src[b];
    }
    k++;
  }
  for (size_t b = 0; b < n * w; b++) {
    base[b] = tmp[b];
  }
}

enum shape {
  SHAPE_RANDOM,
  SHAPE_SORTED,
  SHAPE_REVERSE,
  SHAPE_EQUAL,
  SHAPE_FEW,
  SHAPE_ORGAN,
  SHAPE_COUNT
};

static void fill_shape(unsigned char *base, size_t n, size_t w, enum shape s,
                       uint64_t *state) {
  for (size_t i = 0; i < n; i++) {
    uint64_t key;
    switch (s) {
    case SHAPE_RANDOM:
      key = test_rand(state);
      break;
    case SHAPE_SORTED:
      key = i;
      break;
    case SHAPE_REVERSE:
      key = n - i;
      break;
    case SHAPE_EQUAL:
      key = 7;
      break;
    case SHAPE_FEW:
      key = test_rand(state) % 3;
      break;
    default:
      key = i < n / 2 ? i : n - i;
      break;
    }
    unsigned char *e = base + i * w;
    for (size_t b = 0; b < w; b++) {
      e[b] = (unsigned char)(key >> (8 * ((w - 1 - b) % 8)));
    }
  }
}

static bool check_sort(size_t n, size_t w, enum shape s,
                       int (*cmp)(const void *, const void *),
                       uint64_t *state) {
  unsigned char *a = malloc(n * w + 1), *b = malloc(n * w + 1),
                *tmp = malloc(n * w + 1);
  REQUIRE(a && b && tmp);
  fill_shape(a, n, w, s, state);
  memcpy(b, a, n * w);
  sort_width = w;
  ref_sort(b, tmp, n, w, cmp);
  compares = 0;
  qsort(a, n, w, cmp);
  bool ok = 0 == memcmp(a, b, n * w);
  CHECK_MSG(ok, "qsort n=%zu width=%zu shape %d: wrong order", n, w, s);
  double log2n = n > 1 ? log2((double)n) : 1;
  if (n >= 1000 && compares > 4 * n * log2n) {
    CHECK_MSG(false, "qsort n=%zu width=%zu shape %d: %llu compares", n, w, s,
              (unsigned long long)compares);
    ok = false;
  }
  free(a);
  free(b);
  free(tmp);
  return ok;
}

TEST(qsort_sizes_shapes_and_widths) {
  static const size_t sizes[] = {0, 1, 2, 3, 7, 8, 9, 16, 17, 100, 1000, 5000};
  static const struct {
    size_t w;
    int (*cmp)(const void *, const void *);
  } kinds[] = {{1, cmp_uchar},  {4, cmp_int},   {8, cmp_u64},
               {13, cmp_bytes}, {3, cmp_bytes}, {64, cmp_bytes}};
  uint64_t state = test_seed();
  for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
      for (int s = 0; s < SHAPE_COUNT; s++) {
        size_t w = kinds[k].w;
        if (!check_sort(sizes[i], w, (enum shape)s, kinds[k].cmp, &state)) {
          return;
        }
      }
    }
  }
  int one = 5;
  qsort(&one, 1, sizeof(one), cmp_int);
  CHECK_EQ(one, 5);
}

TEST(bsearch_finds_every_element_and_no_gap) {
  int a[64];
  for (size_t n = 0; n <= 64; n++) {
    for (size_t i = 0; i < n; i++) {
      a[i] = (int)(2 * i + 2);
    }
    for (int key = 0; key <= (int)(2 * n + 3); key++) {
      int *got = bsearch(&key, a, n, sizeof(int), cmp_int);
      bool present = key >= 2 && key <= (int)(2 * n) && 0 == key % 2;
      int *want = present ? &a[key / 2 - 1] : NULL;
      if (got != want) {
        CHECK_MSG(false, "bsearch(%d) in %zu evens: %td, want %td", key, n,
                  got ? got - a : -1, want ? want - a : -1);
        return;
      }
    }
  }
  unsigned char wide[20 * 13];
  sort_width = 13;
  for (size_t i = 0; i < 20; i++) {
    memset(wide + i * 13, (int)(i * 10), 13);
  }
  unsigned char key[13];
  memset(key, 70, 13);
  CHECK(bsearch(key, wide, 20, 13, cmp_bytes) == wide + 7 * 13);
  memset(key, 71, 13);
  CHECK(NULL == bsearch(key, wide, 20, 13, cmp_bytes));
}

TEST(rand_stays_in_range) {
  CHECK_GE((long long)RAND_MAX, 32767);
  CHECK_LE((long long)RAND_MAX, INT_MAX);
  srand(12345);
  unsigned buckets[16] = {0};
  for (int i = 0; i < 16000; i++) {
    int r = rand();
    if (r < 0) {
      CHECK_MSG(false, "rand() call %d returned %d", i, r);
      return;
    }
    buckets[r % 16]++;
  }
  for (int i = 0; i < 16; i++) {
    CHECK_MSG(buckets[i] > 700 && buckets[i] < 1300,
              "rand() %% 16 == %d %u times in 16000", i, buckets[i]);
  }
}

TEST(rand_sequences_follow_srand) {
  int first[32], again[32], other[32], unseeded[32];
  for (int i = 0; i < 32; i++) {
    unseeded[i] = rand();
  }
  srand(7);
  for (int i = 0; i < 32; i++) {
    first[i] = rand();
  }
  srand(8);
  for (int i = 0; i < 32; i++) {
    other[i] = rand();
  }
  srand(7);
  for (int i = 0; i < 32; i++) {
    again[i] = rand();
  }
  CHECK_MEM_EQ(first, again, sizeof(first));
  CHECK(0 != memcmp(first, other, sizeof(first)));
  srand(1);
  for (int i = 0; i < 32; i++) {
    first[i] = rand();
  }
  CHECK_MSG(0 == memcmp(first, unseeded, sizeof(first)),
            "rand() before srand() is not the srand(1) sequence");
}

TEST(setenv_getenv_unsetenv_putenv) {
  CHECK(NULL == getenv("LIBC_TEST_A"));
  CHECK_EQ(setenv("LIBC_TEST_A", "one", 1), 0);
  CHECK_STR_EQ(getenv("LIBC_TEST_A"), "one");
  CHECK(NULL == getenv("LIBC_TEST"));
  CHECK(NULL == getenv("LIBC_TEST_AB"));
  CHECK_EQ(setenv("LIBC_TEST_A", "two", 0), 0);
  CHECK_STR_EQ(getenv("LIBC_TEST_A"), "one");
  CHECK_EQ(setenv("LIBC_TEST_A", "three", 1), 0);
  CHECK_STR_EQ(getenv("LIBC_TEST_A"), "three");
  CHECK_EQ(setenv("LIBC_TEST_E", "", 1), 0);
  CHECK_STR_EQ(getenv("LIBC_TEST_E"), "");
  CHECK_EQ(unsetenv("LIBC_TEST_A"), 0);
  CHECK(NULL == getenv("LIBC_TEST_A"));
  CHECK_EQ(unsetenv("LIBC_TEST_NEVER_SET"), 0);
  CHECK_STR_EQ(getenv("LIBC_TEST_E"), "");

  errno = 0;
  CHECK_EQ(setenv("", "x", 1), -1);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(setenv("A=B", "x", 1), -1);
  CHECK_EQ(errno, EINVAL);

  char name[32], value[32];
  for (int i = 0; i < 300; i++) {
    snprintf(name, sizeof(name), "LIBC_TEST_MANY_%d", i);
    snprintf(value, sizeof(value), "v%d", i * 7);
    if (0 != setenv(name, value, 1)) {
      CHECK_MSG(false, "setenv %s failed", name);
      return;
    }
  }
  for (int i = 0; i < 300; i++) {
    snprintf(name, sizeof(name), "LIBC_TEST_MANY_%d", i);
    snprintf(value, sizeof(value), "v%d", i * 7);
    const char *got = getenv(name);
    if (!got || 0 != strcmp(got, value)) {
      CHECK_MSG(false, "getenv(%s) = %s, want %s", name, got ? got : "(null)",
                value);
      return;
    }
  }

  static char entry[] = "LIBC_TEST_P=first";
  CHECK_EQ(putenv(entry), 0);
  CHECK_STR_EQ(getenv("LIBC_TEST_P"), "first");
  memcpy(entry + 12, "later", 6);
  CHECK_STR_EQ(getenv("LIBC_TEST_P"), "later");
}

static int exit_order;

static void exit_last(void) {
  _exit(exit_order);
}
static void exit_one(void) {
  exit_order = exit_order * 10 + 1;
}
static void exit_two(void) {
  exit_order = exit_order * 10 + 2;
}

static int register_and_exit(void *arg) {
  CHECK_EQ(atexit(exit_last), 0);
  CHECK_EQ(atexit(exit_one), 0);
  CHECK_EQ(atexit(exit_two), 0);
  exit(99);
  return 99;
}

TEST(atexit_handlers_run_in_reverse) {
  CHECK_EQ(test_wait(test_spawn(register_and_exit, NULL), 5000), 21);
}
