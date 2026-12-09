// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guard.h"
#include "harness.h"

// No format attribute: some cases deliberately combine flags GCC warns about.
static int fmt(char *buf, size_t n, const char *f, ...) {
  va_list ap;
  va_start(ap, f);
  int r = vsnprintf(buf, n, f, ap);
  va_end(ap);
  return r;
}

#define CHECK_FMT(want, ...)                                                   \
  do {                                                                         \
    char fb_[512];                                                             \
    const char *fw_ = (want);                                                  \
    int fr_ = fmt(fb_, sizeof(fb_), __VA_ARGS__);                              \
    CHECK_MSG(0 == strcmp(fb_, fw_) && fr_ == (int)strlen(fw_),                \
              "snprintf(%s): \"%s\" (%d), want \"%s\" (%d)", #__VA_ARGS__,     \
              fb_, fr_, fw_, (int)strlen(fw_));                                \
  } while (0)

TEST(printf_integer_limits_and_bases) {
  CHECK_FMT("0", "%d", 0);
  CHECK_FMT("-2147483648", "%d", INT_MIN);
  CHECK_FMT("2147483647", "%i", INT_MAX);
  CHECK_FMT("4294967295", "%u", UINT_MAX);
  CHECK_FMT("-9223372036854775808", "%ld", LONG_MIN);
  CHECK_FMT("-9223372036854775808", "%lld", LLONG_MIN);
  CHECK_FMT("18446744073709551615", "%llu", ULLONG_MAX);
  CHECK_FMT("18446744073709551615", "%lu", ULONG_MAX);
  CHECK_FMT("deadbeef", "%x", 0xdeadbeefu);
  CHECK_FMT("DEADBEEF", "%X", 0xdeadbeefu);
  CHECK_FMT("ffffffff", "%x", -1);
  CHECK_FMT("ffffffffffffffff", "%llx", ULLONG_MAX);
  CHECK_FMT("1777777777777777777777", "%llo", ULLONG_MAX);
  CHECK_FMT("10", "%o", 8u);
  CHECK_FMT("0", "%o", 0u);
  CHECK_FMT("010", "%#o", 8u);
  CHECK_FMT("0", "%#o", 0u);
  CHECK_FMT("0xff", "%#x", 255u);
  CHECK_FMT("0XFF", "%#X", 255u);
  CHECK_FMT("0", "%#x", 0u);
}

TEST(printf_flags_width_precision) {
  CHECK_FMT("   42", "%5d", 42);
  CHECK_FMT("42   |", "%-5d|", 42);
  CHECK_FMT("00042", "%05d", 42);
  CHECK_FMT("-0042", "%05d", -42);
  CHECK_FMT("+42", "%+d", 42);
  CHECK_FMT("-42", "%+d", -42);
  CHECK_FMT(" 42", "% d", 42);
  CHECK_FMT("+42", "%+ d", 42);
  CHECK_FMT(" 0042", "% 05d", 42);
  CHECK_FMT("007", "%.3d", 7);
  CHECK_FMT(" -007", "%5.3d", -7);
  CHECK_FMT("  007", "%05.3d", 7);
  CHECK_FMT("", "%.0d", 0);
  CHECK_FMT("     |", "%5.0d|", 0);
  CHECK_FMT("+", "%+.0d", 0);
  CHECK_FMT("0", "%#.0o", 0u);
  CHECK_FMT("", "%#.0x", 0u);
  CHECK_FMT("7    |", "%-05d|", 7);
  CHECK_FMT("    7", "%*d", 5, 7);
  CHECK_FMT("7    |", "%*d|", -5, 7);
  CHECK_FMT("7  |", "%-*d|", 3, 7);
  CHECK_FMT("007", "%.*d", 3, 7);
  CHECK_FMT("7", "%.*d", -1, 7);
  CHECK_FMT("0x0000ff", "%#08x", 255u);
  CHECK_FMT("    0x00ff", "%#10.4x", 255u);
  CHECK_FMT("0xff    |", "%-#8x|", 255u);
  CHECK_FMT("5", "%+u", 5u);
  CHECK_FMT("00000000000000000000000000000000000000001", "%041d", 1);
}

TEST(printf_length_modifiers) {
  CHECK_FMT("-56", "%hhd", 200);
  CHECK_FMT("44", "%hhu", 300);
  CHECK_FMT("ff", "%hhx", 0x1ff);
  CHECK_FMT("-25536", "%hd", 40000);
  CHECK_FMT("4464", "%hu", 70000);
  CHECK_FMT("-9223372036854775808", "%jd", INTMAX_MIN);
  CHECK_FMT("18446744073709551615", "%ju", UINTMAX_MAX);
  CHECK_FMT("18446744073709551615", "%zu", SIZE_MAX);
  CHECK_FMT("abc", "%zx", (size_t)0xabc);
  CHECK_FMT("-5", "%td", (ptrdiff_t)-5);
  CHECK_FMT("123456789012", "%ld", 123456789012L);
  CHECK_FMT("1 2 3", "%hhd %lld %d", 1, 2LL, 3);
}

TEST(printf_strings_chars_percent) {
  CHECK_FMT("abc", "%s", "abc");
  CHECK_FMT("   ab", "%5s", "ab");
  CHECK_FMT("ab   |", "%-5s|", "ab");
  CHECK_FMT("ab", "%.2s", "abc");
  CHECK_FMT("", "%.0s", "abc");
  CHECK_FMT("abc", "%.10s", "abc");
  CHECK_FMT("    a|", "%5.1s|", "abc");
  CHECK_FMT("ab", "%.*s", 2, "abcdef");
  CHECK_FMT("", "%s%s", "", "");
  CHECK_FMT("A", "%c", 'A');
  CHECK_FMT("  A", "%3c", 'A');
  CHECK_FMT("A  |", "%-3c|", 'A');
  CHECK_FMT("\xe9", "%c", 0xe9);
  CHECK_FMT("%", "%%");
  CHECK_FMT("a%b", "a%%b");
  CHECK_FMT("1%2", "%d%%%d", 1, 2);
  char wide[130];
  memset(wide, ' ', sizeof(wide));
  wide[0] = 'x';
  wide[121] = 'y';
  wide[122] = '\0';
  CHECK_FMT(wide, "x%120sy", "");

  char buf[8];
  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, sizeof(buf), "%c", 0), 1);
  CHECK_EQ(buf[0], 0);
  CHECK_EQ(buf[1], 0);

  char *tail = (char *)guard_tail(3);
  memcpy(tail, "xyz", 3);
  CHECK_FMT("xyz", "%.3s", tail);
  CHECK_FMT("xy|", "%.*s|", 2, tail);
}

TEST(printf_pointer_and_count) {
  CHECK_FMT("0x1234", "%p", (void *)0x1234);
  char want[32];
  snprintf(want, sizeof(want), "0x%llx", (unsigned long long)(uintptr_t)&want);
  CHECK_FMT(want, "%p", (void *)&want);

  char buf[64];
  int n = -1;
  fmt(buf, sizeof(buf), "abc%n", &n);
  CHECK_EQ(n, 3);
  n = -1;
  fmt(buf, sizeof(buf), "%5d%nxyz", 1, &n);
  CHECK_EQ(n, 5);
  long long ln = -1;
  fmt(buf, sizeof(buf), "%s%lln", "hello", &ln);
  CHECK_EQ(ln, 5);
  n = -1;
  fmt(buf, 2, "abcdef%n", &n);
  CHECK_EQ(n, 6);
}

TEST(snprintf_truncation_and_return_value) {
  char buf[16];
  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, 8, "%s", "hello world"), 11);
  CHECK_MEM_EQ(buf, "hello w\0X", 9);

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, 1, "abc"), 3);
  CHECK_EQ(buf[0], '\0');
  CHECK_EQ(buf[1], 'X');

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, 0, "abc"), 3);
  CHECK_EQ(buf[0], 'X');
  CHECK_EQ(fmt(NULL, 0, "%d", 12345), 5);

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, 6, "%d", 12345), 5);
  CHECK_MEM_EQ(buf, "12345\0X", 7);

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, 5, "%d", 12345), 5);
  CHECK_MEM_EQ(buf, "1234\0X", 6);

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, 8, "%100d", 1), 100);
  CHECK_MEM_EQ(buf, "       \0X", 9);

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, sizeof(buf), ""), 0);
  CHECK_EQ(buf[0], '\0');

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(fmt(buf, sizeof(buf), "%s", ""), 0);
  CHECK_EQ(buf[0], '\0');

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(sprintf(buf, "%s", ""), 0);
  CHECK_EQ(buf[0], '\0');

  memset(buf, 'X', sizeof(buf));
  CHECK_EQ(sprintf(buf, "%d-%s", 42, "ok"), 5);
  CHECK_MEM_EQ(buf, "42-ok\0X", 7);
}

static char *aprintf(const char *f, ...) {
  va_list ap, again;
  va_start(ap, f);
  va_copy(again, ap);
  int n = vsnprintf(NULL, 0, f, ap);
  va_end(ap);
  char *out = NULL;
  if (n >= 0 && (out = malloc((size_t)n + 1))) {
    int m = vsnprintf(out, (size_t)n + 1, f, again);
    if (m != n) {
      CHECK_MSG(false, "vsnprintf measured %d, then wrote %d", n, m);
    }
  }
  va_end(again);
  return out;
}

TEST(vsnprintf_measure_then_format) {
  char *s = aprintf("%s-%d-%c-%x", "abc", -12, 'z', 255u);
  REQUIRE(s);
  CHECK_STR_EQ(s, "abc--12-z-ff");
  free(s);

  char big[5001];
  memset(big, 'q', 5000);
  big[5000] = '\0';
  s = aprintf("<%s>%d", big, 7);
  REQUIRE(s);
  CHECK_EQ(strlen(s), 5003);
  CHECK_EQ(s[0], '<');
  CHECK_EQ(s[5000], 'q');
  CHECK_STR_EQ(s + 5001, ">7");
  free(s);
}

TEST(printf_float_basics) {
  CHECK_FMT("0.000000", "%f", 0.0);
  CHECK_FMT("1.500000", "%f", 1.5);
  CHECK_FMT("-0.000000", "%f", -0.0);
  CHECK_FMT("3.142", "%.3f", 3.14159);
  CHECK_FMT("4", "%.0f", 3.7);
  CHECK_FMT("3.", "%#.0f", 3.0);
  CHECK_FMT("      3.14|", "%10.2f|", 3.14159);
  CHECK_FMT("3.14      |", "%-10.2f|", 3.14159);
  CHECK_FMT("-00001.500", "%010.3f", -1.5);
  CHECK_FMT("+2.0", "%+.1f", 2.0);
  CHECK_FMT(" 2.0", "% .1f", 2.0);
  CHECK_FMT("123456789.125000", "%f", 123456789.125);
  CHECK_FMT("0.1", "%.1f", 0.05);
  CHECK_FMT("0.000000", "%f", 1e-7);
  CHECK_FMT("0.0000001000", "%.10f", 1e-7);
  CHECK_FMT("1000.000", "%.3f", 999.9996);
  CHECK_FMT("1.500000", "%Lf", 1.5L);
  CHECK_FMT("0.000000e+00", "%e", 0.0);
  CHECK_FMT("1.234568e+04", "%e", 12345.678);
  CHECK_FMT("-1.23e-04", "%.2e", -0.000123);
  CHECK_FMT("1.000000E+100", "%E", 1e100);
  CHECK_FMT("5e+10", "%.0e", 5e10);
  CHECK_FMT("5.e+10", "%#.0e", 5e10);
  CHECK_FMT("1.00e+01", "%.2e", 9.996);
  CHECK_FMT("0", "%g", 0.0);
  CHECK_FMT("100000", "%g", 100000.0);
  CHECK_FMT("1e+06", "%g", 1e6);
  CHECK_FMT("0.0001", "%g", 0.0001);
  CHECK_FMT("1e-05", "%g", 0.00001);
  CHECK_FMT("1.23457e+08", "%g", 123456789.0);
  CHECK_FMT("1.5", "%g", 1.5);
  CHECK_FMT("3.14", "%.3g", 3.14159);
  CHECK_FMT("1.00000", "%#g", 1.0);
  CHECK_FMT("1E-10", "%G", 1e-10);
  CHECK_FMT("0.3", "%.1g", 0.27);
  CHECK_FMT("1e+06", "%g", 999999.7);
  CHECK_FMT("inf", "%f", (double)INFINITY);
  CHECK_FMT("INF", "%F", (double)INFINITY);
  CHECK_FMT("-inf", "%f", -(double)INFINITY);
  CHECK_FMT("  inf|", "%5f|", (double)INFINITY);
  CHECK_FMT("       inf", "%010f", (double)INFINITY);
  CHECK_FMT("inf", "%e", (double)INFINITY);
  CHECK_FMT("nan", "%f", (double)NAN);
  CHECK_FMT("nan", "%g", (double)NAN);
}

TEST(printf_float_rounds_the_exact_binary_value) {
  CHECK_FMT("2.67", "%.2f", 2.675);
  CHECK_FMT("0", "%.0f", 0.5);
  CHECK_FMT("2", "%.0f", 1.5);
  CHECK_FMT("2", "%.0f", 2.5);
  CHECK_FMT("0.12", "%.2f", 0.125);
  CHECK_FMT("0.2", "%.1f", 0.25);
  CHECK_FMT("1.000e+00", "%.3e", 1.0005);
  CHECK_FMT("9223372036854775808", "%.0f", 9223372036854775808.0);
  CHECK_FMT("10000000000000000000000", "%.0f", 1e22);
  CHECK_FMT("0.10000000000000000555", "%.20f", 0.1);
  CHECK_FMT("0.10000000000000001", "%.17g", 0.1);
  CHECK_FMT("0.33333333333333331", "%.17g", 1.0 / 3);
}

static bool roundtrips(double d, char *buf, size_t n) {
  fmt(buf, n, "%.17g", d);
  char *end;
  double back = strtod(buf, &end);
  return '\0' == *end && 0 == memcmp(&back, &d, sizeof(d));
}

TEST(printf_g17_roundtrips_through_strtod) {
  char buf[64];
  static const double fixed[] = {DBL_MAX, DBL_MIN, 4.9406564584124654e-324,
                                 1.0, 0.1, 1e23, 5e-324, 123456789.987654321,
                                 -2.5e-300};
  for (size_t i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++) {
    uint64_t bits;
    memcpy(&bits, &fixed[i], sizeof(bits));
    CHECK_MSG(roundtrips(fixed[i], buf, sizeof(buf)),
              "bits %016llx printed as %s", (unsigned long long)bits, buf);
  }
  uint64_t state = test_seed();
  uint64_t rounds = test_scale(2000), bad = 0;
  for (uint64_t r = 0; r < rounds; r++) {
    uint64_t bits = test_rand(&state);
    double d;
    memcpy(&d, &bits, sizeof(d));
    if (!isfinite(d)) {
      continue;
    }
    if (!roundtrips(d, buf, sizeof(buf)) && bad++ < 5) {
      CHECK_MSG(false, "bits %016llx printed as %s", (unsigned long long)bits,
                buf);
    }
  }
  if (bad) {
    test_note("%llu of %llu doubles did not round-trip",
              (unsigned long long)bad, (unsigned long long)rounds);
  }
}

TEST(printf_integers_roundtrip_through_strto) {
  uint64_t state = test_seed();
  uint64_t rounds = test_scale(5000);
  char buf[64];
  for (uint64_t r = 0; r < rounds; r++) {
    uint64_t u = test_rand(&state) >> (test_rand(&state) % 64);
    long long s = (long long)u;
    char *end;
    fmt(buf, sizeof(buf), "%lld", s);
    CHECK_EQ(strtoll(buf, &end, 10), s);
    fmt(buf, sizeof(buf), "%+lld", s);
    CHECK_EQ(strtoll(buf, &end, 10), s);
    fmt(buf, sizeof(buf), "%llu", (unsigned long long)u);
    CHECK_EQ(strtoull(buf, &end, 10), u);
    fmt(buf, sizeof(buf), "%llx", (unsigned long long)u);
    CHECK_EQ(strtoull(buf, &end, 16), u);
    fmt(buf, sizeof(buf), "%#llX", (unsigned long long)u);
    CHECK_EQ(strtoull(buf, &end, 0), u);
    fmt(buf, sizeof(buf), "%#llo", (unsigned long long)u);
    CHECK_EQ(strtoull(buf, &end, 0), u);
    if (test_failures()) {
      CHECK_MSG(false, "value %llu (signed %lld), last output \"%s\"",
                (unsigned long long)u, s, buf);
      return;
    }
  }
}

TEST(sscanf_conversions_and_return_values) {
  int a = 0, b = 0, c = 0, d = 0, n = -1;
  CHECK_EQ(sscanf("42 -17 0x1f 017", "%d %d %x %o", &a, &b, &c, &d), 4);
  CHECK_EQ(a, 42);
  CHECK_EQ(b, -17);
  CHECK_EQ(c, 31);
  CHECK_EQ(d, 15);
  CHECK_EQ(sscanf("0x1f 017 9 -0X10", "%i %i %i %i", &a, &b, &c, &d), 4);
  CHECK_EQ(a, 31);
  CHECK_EQ(b, 15);
  CHECK_EQ(c, 9);
  CHECK_EQ(d, -16);

  char s1[16] = "", s2[16] = "";
  CHECK_EQ(sscanf("  hello   world ", "%s %s", s1, s2), 2);
  CHECK_STR_EQ(s1, "hello");
  CHECK_STR_EQ(s2, "world");
  CHECK_EQ(sscanf("abc123", "%[a-z]%d", s1, &a), 2);
  CHECK_STR_EQ(s1, "abc");
  CHECK_EQ(a, 123);
  CHECK_EQ(sscanf("key=value", "%[^=]=%s", s1, s2), 2);
  CHECK_STR_EQ(s1, "key");
  CHECK_STR_EQ(s2, "value");
  CHECK_EQ(sscanf("abcdef", "%3s%s", s1, s2), 2);
  CHECK_STR_EQ(s1, "abc");
  CHECK_STR_EQ(s2, "def");

  CHECK_EQ(sscanf("12345", "%3d%d", &a, &b), 2);
  CHECK_EQ(a, 123);
  CHECK_EQ(b, 45);
  char c1 = 0, c2 = 0;
  CHECK_EQ(sscanf("a,b", "%c,%c", &c1, &c2), 2);
  CHECK_EQ(c1, 'a');
  CHECK_EQ(c2, 'b');
  CHECK_EQ(sscanf(" x", "%c", &c1), 1);
  CHECK_EQ(c1, ' ');
  CHECK_EQ(sscanf("10 20", "%*d %d", &a), 1);
  CHECK_EQ(a, 20);
  CHECK_EQ(sscanf("12abc", "%d%n", &a, &n), 1);
  CHECK_EQ(n, 2);
  CHECK_EQ(sscanf("5 apples", "%d apples%n", &a, &n), 1);
  CHECK_EQ(n, 8);
  CHECK_EQ(sscanf("100%", "%d%%", &a), 1);
  CHECK_EQ(a, 100);

  double x = 0;
  float y = 0;
  CHECK_EQ(sscanf("3.5 -2e3", "%lf %f", &x, &y), 2);
  CHECK(x == 3.5);
  CHECK(y == -2000.0f);

  long long ll = 0;
  unsigned long ul = 0;
  CHECK_EQ(sscanf("9223372036854775807 18446744073709551615", "%lld %lu",
                  &ll, &ul),
           2);
  CHECK_EQ(ll, LLONG_MAX);
  CHECK(ul == ULONG_MAX);

  a = 77;
  CHECK_EQ(sscanf("", "%d", &a), EOF);
  CHECK_EQ(sscanf("   ", "%d", &a), EOF);
  CHECK_EQ(sscanf("x", "%d", &a), 0);
  CHECK_EQ(a, 77);
  CHECK_EQ(sscanf("1 2", "%d %d %d", &a, &b, &c), 2);
  CHECK_EQ(sscanf("1,x", "%d,%d", &a, &b), 1);
  CHECK_EQ(sscanf("1;2", "%d,%d", &a, &b), 1);
}

TEST(open_memstream_grows_and_reports_size) {
  char *buf = NULL;
  size_t size = 12345;
  FILE *f = open_memstream(&buf, &size);
  REQUIRE(f);
  CHECK_EQ(fprintf(f, "hello %d", 42), 8);
  CHECK_EQ(fflush(f), 0);
  REQUIRE(buf);
  CHECK_EQ(size, 8);
  CHECK_STR_EQ(buf, "hello 42");

  enum { MORE = 10000 };
  for (int i = 0; i < MORE; i++) {
    if (EOF == fputc('a' + i % 26, f)) {
      CHECK_MSG(false, "fputc %d failed", i);
      break;
    }
  }
  CHECK_EQ(fclose(f), 0);
  REQUIRE(buf);
  CHECK_EQ(size, 8 + MORE);
  CHECK_EQ(strnlen(buf, 8 + MORE + 1), 8 + MORE);
  for (int i = 0; i < MORE; i++) {
    if (buf[8 + i] != 'a' + i % 26) {
      CHECK_MSG(false, "byte %d is %#x", 8 + i, (unsigned char)buf[8 + i]);
      break;
    }
  }
  free(buf);
}

TEST(open_memstream_seek_rejects_bad_offsets) {
  char *buf = NULL;
  size_t size = 0;
  FILE *f = open_memstream(&buf, &size);
  REQUIRE(f);
  CHECK_EQ(fwrite("abcd", 1, 4, f), 4);
  CHECK_EQ(fflush(f), 0);
  CHECK_EQ(ftell(f), 4);

  errno = 0;
  CHECK_EQ(fseek(f, -1, SEEK_SET), -1);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(fseek(f, -5, SEEK_CUR), -1);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(fseek(f, 0, 42), -1);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(fseek(f, LONG_MAX, SEEK_CUR), -1);
  CHECK_EQ(errno, EOVERFLOW);
  CHECK_EQ(ftell(f), 4);

  CHECK_EQ(fseek(f, 2, SEEK_SET), 0);
  CHECK_EQ(ftell(f), 2);
  CHECK_EQ(fclose(f), 0);
  free(buf);
}
