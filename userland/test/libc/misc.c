// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <float.h>
#include <libgen.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "harness.h"

static jmp_buf jump;

static __attribute__((noipa)) void jump_back(int value) {
  longjmp(jump, value);
}

TEST(longjmp_zero_becomes_one) {
  volatile int calls = 0;
  int r = setjmp(jump);
  calls++;
  if (1 == calls) {
    CHECK_EQ(r, 0);
    jump_back(0);
  }
  CHECK_EQ(calls, 2);
  CHECK_EQ(r, 1);

  volatile int round = 0;
  r = setjmp(jump);
  if (0 == round++) {
    jump_back(-7);
  }
  CHECK_EQ(r, -7);
}

static __attribute__((noinline)) int recurse_then_jump(int depth,
                                                       volatile char *sink) {
  char frame[256];
  memset(frame, depth, sizeof(frame));
  sink[depth % 16] = frame[depth % 256];
  if (0 == depth) {
    jump_back(42);
    return 0;
  }
  return recurse_then_jump(depth - 1, sink) + frame[0];
}

TEST(longjmp_unwinds_deep_frames) {
  volatile long counter = 1000;
  volatile double scale = 2.5;
  volatile char sink[16];
  int r = setjmp(jump);
  if (0 == r) {
    counter = 1234;
    scale = 0.75;
    recurse_then_jump(500, sink);
    CHECK_MSG(false, "recursion returned");
  }
  CHECK_EQ(r, 42);
  CHECK_EQ(counter, 1234);
  CHECK(0.75 == scale);
  char buf[32];
  snprintf(buf, sizeof(buf), "%.2f", scale * 2);
  CHECK_STR_EQ(buf, "1.50");
}

TEST(setjmp_nested_buffers) {
  jmp_buf outer, inner;
  volatile int trail = 0;
  int r = setjmp(outer);
  if (0 == r) {
    trail = trail * 10 + 1;
    int s = setjmp(inner);
    if (0 == s) {
      trail = trail * 10 + 2;
      longjmp(inner, 5);
    }
    CHECK_EQ(s, 5);
    trail = trail * 10 + 3;
    longjmp(outer, 9);
  }
  CHECK_EQ(r, 9);
  CHECK_EQ(trail, 123);
}

static bool ctype_want(int k, int c) {
  if (c < 0 || c > 127) {
    return false;
  }
  bool upper = c >= 'A' && c <= 'Z', lower = c >= 'a' && c <= 'z';
  bool digit = c >= '0' && c <= '9';
  bool graph = c >= 0x21 && c <= 0x7e;
  switch (k) {
  case 0:
    return upper || lower;
  case 1:
    return digit;
  case 2:
    return digit || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  case 3:
    return upper || lower || digit;
  case 4:
    return c == ' ' || (c >= '\t' && c <= '\r');
  case 5:
    return upper;
  case 6:
    return lower;
  case 7:
    return c >= 0x20 && c <= 0x7e;
  case 8:
    return graph;
  case 9:
    return graph && !(upper || lower || digit);
  case 10:
    return c < 0x20 || c == 0x7f;
  default:
    return c == ' ' || c == '\t';
  }
}

static bool ctype_got(int k, int c) {
  switch (k) {
  case 0:
    return isalpha(c);
  case 1:
    return isdigit(c);
  case 2:
    return isxdigit(c);
  case 3:
    return isalnum(c);
  case 4:
    return isspace(c);
  case 5:
    return isupper(c);
  case 6:
    return islower(c);
  case 7:
    return isprint(c);
  case 8:
    return isgraph(c);
  case 9:
    return ispunct(c);
  case 10:
    return iscntrl(c);
  default:
    return isblank(c);
  }
}

TEST(ctype_matches_c_locale_for_every_value) {
  static const char *names[] = {"alpha", "digit", "xdigit", "alnum",
                                "space", "upper", "lower",  "print",
                                "graph", "punct", "cntrl",  "blank"};
  for (int k = 0; k < 12; k++) {
    int wrong = 0, first[3] = {0};
    for (int c = -1; c <= 255; c++) {
      if (ctype_want(k, c) != ctype_got(k, c) && wrong++ < 3) {
        first[wrong - 1] = c;
      }
    }
    CHECK_MSG(0 == wrong, "is%s wrong for %d values, first %d %d %d", names[k],
              wrong, first[0], first[1], first[2]);
  }
  for (int c = -1; c <= 255; c++) {
    int up = (c >= 'a' && c <= 'z') ? c - 32 : c;
    int low = (c >= 'A' && c <= 'Z') ? c + 32 : c;
    if (toupper(c) != up || tolower(c) != low) {
      CHECK_MSG(false, "toupper(%d) = %d, tolower = %d", c, toupper(c),
                tolower(c));
      break;
    }
  }
}

static void copy_path(char *buf, const char *in) {
  size_t i = 0;
  for (; in[i]; i++) {
    buf[i] = in[i];
  }
  buf[i] = '\0';
}

static void check_basename(const char *in, const char *want) {
  char buf[64];
  copy_path(buf, in);
  const char *got = basename(buf);
  CHECK_MSG(got && 0 == strcmp(got, want),
            "basename(\"%s\") = \"%s\", want \"%s\"", in, got ? got : "(null)",
            want);
}

static void check_dirname(const char *in, const char *want,
                          const char *also_ok) {
  char buf[64];
  copy_path(buf, in);
  const char *got = dirname(buf);
  bool ok =
      got && (0 == strcmp(got, want) || (also_ok && 0 == strcmp(got, also_ok)));
  CHECK_MSG(ok, "dirname(\"%s\") = \"%s\", want \"%s\"", in,
            got ? got : "(null)", want);
}

TEST(basename_dirname_posix_cases) {
  check_basename("/usr/lib", "lib");
  check_basename("/usr/", "usr");
  check_basename("usr", "usr");
  check_basename("/", "/");
  check_basename("", ".");
  check_basename("a/", "a");
  check_basename("a//", "a");
  check_basename("///a///", "a");
  check_basename(".", ".");
  check_basename("..", "..");
  check_basename("a/b/c.txt", "c.txt");
  CHECK_STR_EQ(basename(NULL), ".");

  check_dirname("/usr/lib", "/usr", NULL);
  check_dirname("/usr/", "/", NULL);
  check_dirname("usr", ".", NULL);
  check_dirname("/", "/", NULL);
  check_dirname("", ".", NULL);
  check_dirname("a/", ".", NULL);
  check_dirname("a/b", "a", NULL);
  check_dirname("a//b", "a", NULL);
  check_dirname("/a", "/", NULL);
  check_dirname("a/b/", "a", NULL);
  check_dirname("/a//b//", "/a", NULL);
  check_dirname(".", ".", NULL);
  check_dirname("..", ".", NULL);
  check_dirname("//", "/", "//");
  check_dirname("//a", "/", "//");
  check_dirname("///", "/", NULL);
  CHECK_STR_EQ(dirname(NULL), ".");
}

struct known_time {
  long long t;
  int year, mon, mday, hour, min, sec, wday, yday;
};

static const struct known_time known_times[] = {
    {0, 1970, 0, 1, 0, 0, 0, 4, 0},
    {-1, 1969, 11, 31, 23, 59, 59, 3, 364},
    {951782400, 2000, 1, 29, 0, 0, 0, 2, 59},
    {951868800, 2000, 2, 1, 0, 0, 0, 3, 60},
    {1234567890, 2009, 1, 13, 23, 31, 30, 5, 43},
    {1709251199, 2024, 1, 29, 23, 59, 59, 4, 59},
    {2147483647, 2038, 0, 19, 3, 14, 7, 2, 18},
    {-2147483647 - 1, 1901, 11, 13, 20, 45, 52, 5, 346},
};
#define KNOWN_COUNT (sizeof(known_times) / sizeof(known_times[0]))

static const struct known_time wide_times[] = {
    {2147483648LL, 2038, 0, 19, 3, 14, 8, 2, 18},
    {4102444800LL, 2100, 0, 1, 0, 0, 0, 5, 0},
    {4107542400LL, 2100, 2, 1, 0, 0, 0, 1, 59},
    {253402300799LL, 9999, 11, 31, 23, 59, 59, 5, 364},
    {-2208988800LL, 1900, 0, 1, 0, 0, 0, 1, 0},
};
#define WIDE_COUNT (sizeof(wide_times) / sizeof(wide_times[0]))

static void check_gmtime(const struct known_time *k) {
  time_t t = (time_t)k->t;
  struct tm tm;
  memset(&tm, 0x55, sizeof(tm));
  REQUIRE(gmtime_r(&t, &tm) == &tm);
  CHECK_MSG(tm.tm_year == k->year - 1900 && tm.tm_mon == k->mon &&
                tm.tm_mday == k->mday && tm.tm_hour == k->hour &&
                tm.tm_min == k->min && tm.tm_sec == k->sec &&
                tm.tm_wday == k->wday && tm.tm_yday == k->yday,
            "gmtime(%lld) = %d-%02d-%02d %02d:%02d:%02d wday %d yday %d", k->t,
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min,
            tm.tm_sec, tm.tm_wday, tm.tm_yday);
}

TEST(gmtime_known_timestamps) {
  for (size_t i = 0; i < KNOWN_COUNT; i++) {
    check_gmtime(&known_times[i]);
  }
  time_t zero = 0;
  struct tm *shared = gmtime(&zero);
  REQUIRE(shared);
  CHECK_EQ(shared->tm_year, 70);
}

TEST(time_t_reaches_past_2038) {
  CHECK_GE(sizeof(time_t), 8);
  if (sizeof(time_t) < 8) {
    return;
  }
  REQUIRE(0 == setenv("TZ", "UTC", 1));
  for (size_t i = 0; i < WIDE_COUNT; i++) {
    const struct known_time *k = &wide_times[i];
    check_gmtime(k);
    struct tm tm = {0};
    tm.tm_year = k->year - 1900;
    tm.tm_mon = k->mon;
    tm.tm_mday = k->mday;
    tm.tm_hour = k->hour;
    tm.tm_min = k->min;
    tm.tm_sec = k->sec;
    CHECK_EQ(mktime(&tm), k->t);
  }
}

static time_t utc_mktime(int year, int mon, int mday, int hour, int min,
                         int sec, struct tm *out) {
  struct tm tm = {0};
  tm.tm_year = year - 1900;
  tm.tm_mon = mon;
  tm.tm_mday = mday;
  tm.tm_hour = hour;
  tm.tm_min = min;
  tm.tm_sec = sec;
  tm.tm_isdst = 0;
  time_t t = mktime(&tm);
  if (out) {
    *out = tm;
  }
  return t;
}

TEST(mktime_normalizes_and_inverts_gmtime) {
  REQUIRE(0 == setenv("TZ", "UTC", 1));
  for (size_t i = 0; i < KNOWN_COUNT; i++) {
    const struct known_time *k = &known_times[i];
    CHECK_EQ(
        utc_mktime(k->year, k->mon, k->mday, k->hour, k->min, k->sec, NULL),
        k->t);
  }

  struct tm tm;
  CHECK_EQ(utc_mktime(2024, 0, 32, 0, 0, 0, &tm), 1706745600);
  CHECK_EQ(tm.tm_mon, 1);
  CHECK_EQ(tm.tm_mday, 1);
  CHECK_EQ(tm.tm_wday, 4);
  CHECK_EQ(tm.tm_yday, 31);
  CHECK_EQ(utc_mktime(2024, 2, 0, 0, 0, 0, &tm), 1709164800);
  CHECK_EQ(tm.tm_mon, 1);
  CHECK_EQ(tm.tm_mday, 29);
  CHECK_EQ(utc_mktime(2023, 13, 1, 0, 0, 0, &tm), 1706745600);
  CHECK_EQ(tm.tm_year, 124);
  CHECK_EQ(tm.tm_mon, 1);
  CHECK_EQ(utc_mktime(2024, -1, 1, 0, 0, 0, &tm), 1701388800);
  CHECK_EQ(tm.tm_year, 123);
  CHECK_EQ(tm.tm_mon, 11);
  CHECK_EQ(utc_mktime(1970, 0, 1, 0, 0, -1, &tm), -1);
  CHECK_EQ(tm.tm_year, 69);
  CHECK_EQ(tm.tm_sec, 59);
  CHECK_EQ(utc_mktime(1970, 0, 1, 25, 61, 3661, &tm),
           25 * 3600 + 61 * 60 + 3661);
  CHECK_EQ(tm.tm_mday, 2);
  CHECK_EQ(tm.tm_hour, 3);
  CHECK_EQ(tm.tm_min, 2);
  CHECK_EQ(tm.tm_sec, 1);

  uint64_t state = test_seed();
  for (int i = 0; i < 2000; i++) {
    time_t t =
        (time_t)((long long)(test_rand(&state) % 4294967296ULL) - 2147483648LL);
    struct tm g;
    REQUIRE(gmtime_r(&t, &g));
    g.tm_isdst = 0;
    time_t back = mktime(&g);
    if (back != t) {
      CHECK_MSG(false, "mktime(gmtime(%lld)) = %lld", (long long)t,
                (long long)back);
      return;
    }
  }
}

TEST(strftime_formats_fields) {
  time_t t = 1234567890;
  struct tm tm;
  REQUIRE(gmtime_r(&t, &tm));
  char buf[128];
  size_t n = strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
  CHECK_EQ(n, 19);
  CHECK_STR_EQ(buf, "2009-02-13 23:31:30");
  n = strftime(buf, sizeof(buf), "%a %A %b %B %j %y %d %e %%", &tm);
  CHECK_STR_EQ(buf, "Fri Friday Feb February 044 09 13 13 %");
  CHECK_EQ(n, strlen("Fri Friday Feb February 044 09 13 13 %"));
  n = strftime(buf, sizeof(buf), "%I %p %w %u", &tm);
  CHECK_STR_EQ(buf, "11 PM 5 5");
  n = strftime(buf, sizeof(buf), "", &tm);
  CHECK_EQ(n, 0);
  n = strftime(buf, 5, "%Y-%m-%d", &tm);
  CHECK_EQ(n, 0);
}

TEST(asctime_fixed_layout) {
  time_t t = 0;
  struct tm tm;
  REQUIRE(gmtime_r(&t, &tm));
  char buf[26];
  CHECK_STR_EQ(asctime_r(&tm, buf), "Thu Jan  1 00:00:00 1970\n");
  t = 1234567890;
  REQUIRE(gmtime_r(&t, &tm));
  CHECK_STR_EQ(asctime(&tm), "Fri Feb 13 23:31:30 2009\n");
  CHECK(0.0 == difftime(5, 5));
  CHECK(-3.0 == difftime(2, 5));
}

TEST(getopt_flags_arguments_and_operands) {
  char a0[] = "prog", a1[] = "-a", a2[] = "-b", a3[] = "val", a4[] = "file";
  char *argv[] = {a0, a1, a2, a3, a4, NULL};
  opterr = 0;
  CHECK_EQ(getopt(5, argv, "ab:"), 'a');
  CHECK_EQ(getopt(5, argv, "ab:"), 'b');
  CHECK(optarg == a3);
  CHECK_EQ(getopt(5, argv, "ab:"), -1);
  CHECK_EQ(optind, 4);
}

TEST(getopt_grouped_and_attached) {
  char a0[] = "prog", a1[] = "-ab", a2[] = "-cfoo", a3[] = "-c", a4[] = "bar",
       a5[] = "x";
  char *argv[] = {a0, a1, a2, a3, a4, a5, NULL};
  opterr = 0;
  CHECK_EQ(getopt(6, argv, "abc:"), 'a');
  CHECK_EQ(getopt(6, argv, "abc:"), 'b');
  CHECK_EQ(getopt(6, argv, "abc:"), 'c');
  CHECK_STR_EQ(optarg, "foo");
  CHECK_EQ(getopt(6, argv, "abc:"), 'c');
  CHECK(optarg == a4);
  CHECK_EQ(getopt(6, argv, "abc:"), -1);
  CHECK_EQ(optind, 5);
}

TEST(getopt_double_dash_ends_options) {
  char a0[] = "prog", a1[] = "-a", a2[] = "--", a3[] = "-b";
  char *argv[] = {a0, a1, a2, a3, NULL};
  opterr = 0;
  CHECK_EQ(getopt(4, argv, "ab"), 'a');
  CHECK_EQ(getopt(4, argv, "ab"), -1);
  CHECK_EQ(optind, 3);
}

TEST(getopt_unknown_option_and_missing_argument) {
  char a0[] = "prog", a1[] = "-z", a2[] = "-b";
  char *argv[] = {a0, a1, a2, NULL};
  opterr = 0;
  CHECK_EQ(getopt(3, argv, ":ab:"), '?');
  CHECK_EQ(optopt, 'z');
  CHECK_EQ(getopt(3, argv, ":ab:"), ':');
  CHECK_EQ(optopt, 'b');
  CHECK_EQ(optind, 3);
}

static const double PI = 3.14159265358979323846;

static bool near(double got, double want, double rel) {
  if (got == want) {
    return true;
  }
  return fabs(got - want) <= rel * fabs(want);
}

TEST(math_exact_results) {
  CHECK(2.0 == sqrt(4.0));
  CHECK(1024.0 == pow(2.0, 10.0));
  CHECK(0.5 == pow(2.0, -1.0));
  CHECK(1.0 == pow(0.0, 0.0));
  CHECK(1.0 == pow(NAN, 0.0));
  CHECK(-8.0 == pow(-2.0, 3.0));
  CHECK(-2.0 == floor(-1.5));
  CHECK(-1.0 == ceil(-1.5));
  CHECK(-1.0 == trunc(-1.7));
  CHECK(3.0 == round(2.5));
  CHECK(-3.0 == round(-2.5));
  CHECK(2.0 == rint(2.5));
  CHECK(4.0 == rint(3.5));
  CHECK_EQ(lround(-2.5), -3);
  CHECK_EQ(llrint(2.5), 2);
  CHECK(-1.0 == fmod(-7.0, 3.0));
  CHECK(1.0 == fmod(7.0, -3.0));
  CHECK(-1.0 == remainder(7.0, 2.0));
  CHECK(5.0 == hypot(3.0, 4.0));
  CHECK(1.0 == exp(0.0));
  CHECK(0.0 == log(1.0));
  CHECK(10.0 == log2(1024.0));
  CHECK(3.0 == log10(1000.0));
  int e = 0;
  CHECK(0.5 == frexp(8.0, &e));
  CHECK_EQ(e, 4);
  CHECK(6.0 == ldexp(0.75, 3));
  double ip = 0;
  CHECK(-0.25 == modf(-3.25, &ip));
  CHECK(-3.0 == ip);
  CHECK(-1.0 == copysign(1.0, -0.0));
  CHECK(!signbit(fabs(-0.0)));
  CHECK(DBL_EPSILON == nextafter(1.0, 2.0) - 1.0);
  CHECK(1.0 == fmax(NAN, 1.0));
  CHECK(1.0 == fmin(1.0, NAN));
  CHECK(0.0 == sin(0.0));
  CHECK(1.0 == cos(0.0));
  CHECK(PI == atan2(0.0, -1.0));
  CHECK(-PI == atan2(-0.0, -1.0));
  CHECK(PI / 2 == atan2(1.0, 0.0));
}

TEST(math_special_values) {
  CHECK(isnan(sqrt(-1.0)));
  CHECK(isnan(log(-1.0)));
  CHECK(isnan(pow(-8.0, 1.0 / 3.0)));
  CHECK(isinf(log(0.0)) && log(0.0) < 0);
  CHECK(isinf(exp(1000.0)) && exp(1000.0) > 0);
  CHECK(0.0 == exp(-1000.0));
  CHECK(isinf(pow(10.0, 400.0)));
  CHECK(isnan(fmod(1.0, 0.0)));
  CHECK(isnan(NAN));
  CHECK(!isnan(INFINITY));
  CHECK(isinf(HUGE_VAL));
  CHECK(!isfinite(INFINITY));
  CHECK(isfinite(DBL_MAX));
  CHECK(signbit(-0.0));
  CHECK(signbit(copysign(NAN, -1.0)));
  CHECK(fpclassify(DBL_MIN / 2) == FP_SUBNORMAL);
  CHECK(fpclassify(0.0) == FP_ZERO);
  CHECK(fpclassify(1.0) == FP_NORMAL);
  CHECK(fpclassify(INFINITY) == FP_INFINITE);
  CHECK(fpclassify(NAN) == FP_NAN);
  CHECK(isinf(tan(PI / 2)) || fabs(tan(PI / 2)) > 1e15);
}

TEST(math_transcendental_accuracy) {
  const double r = 4 * DBL_EPSILON;
  CHECK(near(sqrt(2.0) * sqrt(2.0), 2.0, r));
  CHECK(near(exp(1.0), 2.718281828459045, r));
  CHECK(near(log(2.718281828459045), 1.0, r));
  CHECK(near(log(10.0), 2.302585092994046, r));
  CHECK(near(sin(PI / 6), 0.5, r));
  CHECK(near(cos(PI / 3), 0.5, r));
  CHECK(near(tan(PI / 4), 1.0, r));
  CHECK(near(atan(1.0), PI / 4, r));
  CHECK(near(asin(1.0), PI / 2, r));
  CHECK(near(acos(-1.0), PI, r));
  CHECK(near(sinh(1.0), 1.1752011936438014, r));
  CHECK(near(tanh(0.5), 0.46211715726000974, r));
  CHECK(near(expm1(1e-10), 1.00000000005e-10, r));
  CHECK(near(log1p(1e-10), 9.9999999995e-11, r));
  CHECK(near(pow(2.0, 0.5), 1.4142135623730951, r));
  CHECK(near(pow(10.0, -3.0), 0.001, r));
  CHECK(near(erf(1.0), 0.8427007929497149, r));
  CHECK(near(tgamma(5.0), 24.0, r));
  CHECK(near(cbrt(27.0), 3.0, r));
  CHECK(near(cbrt(-8.0), -2.0, r));
  CHECK(near(sin(1e6), -0.34999350217129294, 1e-12));
  CHECK(near(cos(1e22), 0.5232147853951389, 1e-12));
  double s, c;
  s = sin(0.7);
  c = cos(0.7);
  CHECK(near(s * s + c * c, 1.0, r));
  CHECK(near(sinf(0.5f), 0.47942554f, 4 * FLT_EPSILON));
  CHECK(near(sqrtf(2.0f), 1.4142135f, FLT_EPSILON));
}
