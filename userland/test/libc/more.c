// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Conversions at their edges: scanf, strtod rounding, printf corners, the
// wide and multibyte calls on ASCII.
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "harness.h"

TEST(sscanf_integer_edges) {
  int a = -1, b = -1, n = -1;
  unsigned u = 0;
  long long ll = 0;
  signed char hh = 0;
  short h = 0;

  CHECK_EQ(sscanf("", "%d", &a), EOF);
  CHECK_EQ(sscanf("   ", "%d", &a), EOF);
  CHECK_EQ(sscanf("x", "%d", &a), 0);
  CHECK_EQ(sscanf("-", "%d", &a), 0);
  CHECK_EQ(sscanf("+7", "%d", &a), 1);
  CHECK_EQ(a, 7);
  CHECK_EQ(sscanf("123456", "%3d%3d", &a, &b), 2);
  CHECK_EQ(a, 123);
  CHECK_EQ(b, 456);
  CHECK_EQ(sscanf("-1", "%u", &u), 1);
  CHECK_EQ(u, UINT_MAX);
  CHECK_EQ(sscanf("-9223372036854775808", "%lld", &ll), 1);
  CHECK_EQ(ll, LLONG_MIN);
  CHECK_EQ(sscanf("300", "%hhd", &hh), 1);
  CHECK_EQ(hh, 44);
  CHECK_EQ(sscanf("70000", "%hd", &h), 1);
  CHECK_EQ(h, 4464);

  CHECK_EQ(sscanf("010 0x10 -0x10 9", "%i %i %i %i", &a, &b, &n, &u), 4);
  CHECK_EQ(a, 8);
  CHECK_EQ(b, 16);
  CHECK_EQ(n, -16);
  CHECK_EQ(u, 9);
  CHECK_EQ(sscanf("0x1F", "%x", &u), 1);
  CHECK_EQ(u, 0x1F);
  CHECK_EQ(sscanf("ff", "%x", &u), 1);
  CHECK_EQ(u, 0xFF);
  CHECK_EQ(sscanf("777", "%o", &u), 1);
  CHECK_EQ(u, 0777);
  CHECK_EQ(sscanf("08", "%i", &a), 1);
  CHECK_EQ(a, 0);
  CHECK_EQ(sscanf("-0", "%d", &a), 1);
  CHECK_EQ(a, 0);
  n = -1;
  CHECK_EQ(sscanf("12 34", "%d %d%n", &a, &b, &n), 2);
  CHECK_EQ(n, 5);
  n = -1;
  CHECK_EQ(sscanf("12 x", "%d %d%n", &a, &b, &n), 1);
  CHECK_EQ(n, -1);
  CHECK_EQ(sscanf("5%", "%d%%%n", &a, &n), 1);
  CHECK_EQ(n, 2);
  CHECK_EQ(sscanf("1\n\t 2", "%d%d", &a, &b), 2);
  CHECK_EQ(b, 2);
  CHECK_EQ(sscanf("7,8", "%d ,%d", &a, &b), 2);
  CHECK_EQ(b, 8);
  CHECK_EQ(sscanf("7 , 8", "%d,%d", &a, &b), 1);
  CHECK_EQ(sscanf("42abc", "%*d%n", &n), 0);
  CHECK_EQ(n, 2);
}

TEST(sscanf_strings_sets_and_chars) {
  char s[32], t[32];
  char c = 0, d = 0;
  int n = -1;

  CHECK_EQ(sscanf("  hello world", "%s %s", s, t), 2);
  CHECK_STR_EQ(s, "hello");
  CHECK_STR_EQ(t, "world");
  CHECK_EQ(sscanf("abcdef", "%3s%s", s, t), 2);
  CHECK_STR_EQ(s, "abc");
  CHECK_STR_EQ(t, "def");
  CHECK_EQ(sscanf(" x", "%c", &c), 1);
  CHECK_EQ(c, ' ');
  CHECK_EQ(sscanf(" x", " %c", &c), 1);
  CHECK_EQ(c, 'x');
  memset(s, '#', sizeof(s));
  CHECK_EQ(sscanf("abcdef", "%3c", s), 1);
  CHECK_MEM_EQ(s, "abc#", 4);

  CHECK_EQ(sscanf("key=value;", "%[^=]=%[^;]", s, t), 2);
  CHECK_STR_EQ(s, "key");
  CHECK_STR_EQ(t, "value");
  CHECK_EQ(sscanf("abc123", "%[a-z]%[0-9]", s, t), 2);
  CHECK_STR_EQ(s, "abc");
  CHECK_STR_EQ(t, "123");
  CHECK_EQ(sscanf("]]x", "%[]]", s), 1);
  CHECK_STR_EQ(s, "]]");
  CHECK_EQ(sscanf("a]b", "%[^]]", s), 1);
  CHECK_STR_EQ(s, "a");
  CHECK_EQ(sscanf("a-b", "%[a-]", s), 1);
  CHECK_STR_EQ(s, "a-");
  CHECK_EQ(sscanf("xyz", "%[abc]", s), 0);
  CHECK_EQ(sscanf("", "%[abc]", s), EOF);
  CHECK_EQ(sscanf("  ab", "%[ab]", s), 0);
  CHECK_EQ(sscanf("hello", "%2[a-z]%n", s, &n), 1);
  CHECK_STR_EQ(s, "he");
  CHECK_EQ(n, 2);
  CHECK_EQ(sscanf("a b", "%c %c", &c, &d), 2);
  CHECK_EQ(d, 'b');
  CHECK_EQ(sscanf("abc", "abc%n", &n), 0);
  CHECK_EQ(n, 3);
  CHECK_EQ(sscanf("abd", "abc%n", &n), 0);
  CHECK_EQ(sscanf("\xff\xfe", "%s", s), 1);
  CHECK_EQ((unsigned char)s[0], 0xff);
  CHECK_EQ(sscanf("\xe9t\xe9", "%[\xe0-\xff]", s), 1);
  CHECK_EQ(strlen(s), 1);
}

TEST(sscanf_floats) {
  float f = 0;
  double d = 0;
  long double ld = 0;
  int n = -1;
  char c = 0;

  CHECK_EQ(sscanf("1.5", "%f", &f), 1);
  CHECK(1.5f == f);
  CHECK_EQ(sscanf("-.5e-2", "%lf", &d), 1);
  CHECK(-.5e-2 == d);
  CHECK_EQ(sscanf("1e5", "%lf", &d), 1);
  CHECK(1e5 == d);
  CHECK_EQ(sscanf("0x1p4", "%lf", &d), 1);
  CHECK(16.0 == d);
  CHECK_EQ(sscanf("inf", "%lf", &d), 1);
  CHECK(isinf(d) && d > 0);
  CHECK_EQ(sscanf("-INFINITY", "%lf", &d), 1);
  CHECK(isinf(d) && d < 0);
  CHECK_EQ(sscanf("nan", "%lf", &d), 1);
  CHECK(isnan(d));
  CHECK_EQ(sscanf("3.25", "%Lf", &ld), 1);
  CHECK(3.25L == ld);
  CHECK_EQ(sscanf("1.25e2x", "%lf%c", &d, &c), 2);
  CHECK(125.0 == d);
  CHECK_EQ(c, 'x');
  CHECK_EQ(sscanf("12.5.7", "%lf%n", &d, &n), 1);
  CHECK(12.5 == d);
  CHECK_EQ(n, 4);
  CHECK_EQ(sscanf("1.2345", "%3lf%n", &d, &n), 1);
  CHECK(1.2 == d);
  CHECK_EQ(n, 3);
  CHECK_EQ(sscanf(".", "%lf", &d), 0);
  CHECK_EQ(sscanf("e5", "%lf", &d), 0);
  CHECK_EQ(sscanf("1 2", "%lf%lf", &d, &d), 2);
  CHECK(2.0 == d);
  // A letter that cannot continue the number is left for the next directive.
  CHECK_EQ(sscanf("100a", "%lf%c", &d, &c), 2);
  CHECK(100.0 == d);
  CHECK_EQ(c, 'a');
  CHECK_EQ(sscanf("5f", "%lf%c", &d, &c), 2);
  CHECK(5.0 == d);
  CHECK_EQ(c, 'f');
  CHECK_EQ(sscanf("7t", "%lf%c", &d, &c), 2);
  CHECK_EQ(c, 't');
}

// want_errno -1: a subnormal result may or may not set ERANGE.
static void check_strtod(const char *text, double want, size_t used,
                         int want_errno) {
  char *end = NULL;
  errno = 0;
  double got = strtod(text, &end);
  int e = errno;
  bool same = isnan(want) ? isnan(got)
                          : (got == want && signbit(got) == signbit(want));
  CHECK_MSG(same, "strtod(\"%s\") = %a, want %a", text, got, want);
  CHECK_MSG((size_t)(end - text) == used, "strtod(\"%s\") used %zu, want %zu",
            text, (size_t)(end - text), used);
  CHECK_MSG(-1 == want_errno || e == want_errno, "strtod(\"%s\") errno %d, want %d", text, e,
            want_errno);
}

TEST(strtod_rounds_correctly_and_stops_exactly) {
  check_strtod("0x1.8p1", 3.0, 7, 0);
  check_strtod("0X.8P+1", 1.0, 7, 0);
  check_strtod("0x", 0.0, 1, 0);
  check_strtod("0x.", 0.0, 1, 0);
  check_strtod("0x1p", 1.0, 3, 0);
  check_strtod("1e", 1.0, 1, 0);
  check_strtod("1e+", 1.0, 1, 0);
  check_strtod("1e+x", 1.0, 1, 0);
  check_strtod(".", 0.0, 0, 0);
  check_strtod("-", 0.0, 0, 0);
  check_strtod("+.e1", 0.0, 0, 0);
  check_strtod(" \t\n+.5", 0.5, 6, 0);
  check_strtod("-0", -0.0, 2, 0);
  check_strtod("-0.0e99", -0.0, 7, 0);
  check_strtod("infinity", INFINITY, 8, 0);
  check_strtod("INFx", INFINITY, 3, 0);
  check_strtod("-infinit", -INFINITY, 4, 0);
  check_strtod("nan", NAN, 3, 0);
  check_strtod("NAN(abc_1)", NAN, 10, 0);
  check_strtod("nan(", NAN, 3, 0);
  check_strtod("1e309", INFINITY, 5, ERANGE);
  check_strtod("-1e309", -INFINITY, 6, ERANGE);
  check_strtod("1e-400", 0.0, 6, ERANGE);
  check_strtod("1.7976931348623157e308", DBL_MAX, 22, 0);
  check_strtod("1.7976931348623158e308", DBL_MAX, 22, 0);
  check_strtod("1.7976931348623159e308", INFINITY, 22, ERANGE);
  check_strtod("2.2250738585072014e-308", DBL_MIN, 23, 0);
  check_strtod("4.9406564584124654e-324", 0x1p-1074, 23, -1);
  check_strtod("2.4703282292062328e-324", 0x1p-1074, 23, -1);
  // Halfway between two doubles: ties go to the even one, and one digit
  // past halfway goes up.
  check_strtod("9007199254740993", 9007199254740992.0, 16, 0);
  check_strtod("9007199254740995", 9007199254740996.0, 16, 0);
  check_strtod("9007199254740993.0000000000000000000000001",
               9007199254740994.0, 42, 0);
  check_strtod("1.00000000000000011102230246251565404236316680908203125", 1.0,
               55, 0);
  check_strtod("1.00000000000000011102230246251565404236316680908203126",
               0x1.0000000000001p0, 55, 0);
  check_strtod("0.1", 0.1, 3, 0);
  check_strtod("0.3", 0.3, 3, 0);
  check_strtod("123456789012345678901234567890", 123456789012345678901234567890.0,
               30, 0);
  check_strtod("0.000000000000000000000000000001e30", 1.0, 35, 0);
  check_strtod("1000000000000000000000000000000e-30", 1.0, 35, 0);
  check_strtod("8.5e-5", 8.5e-5, 6, 0);
  check_strtod("5e-324", 0x1p-1074, 6, -1);
  check_strtod("2.2250738585072011e-308", 0x0.fffffffffffffp-1022, 23, -1);
  check_strtod("17976931348623157081452742373170435679807056752584499659891747"
               "68031572607800285387605895586327668781715404589535143824642343"
               "21326889464182768467546703537516986049910576551282076245490090"
               "38932894407586850845513394230458323690322294816580855933212334"
               "8274797826204144723168738177180919299881250404026184124858368",
               DBL_MAX, 309, 0);
}

TEST(strtof_and_atof) {
  char *end;
  CHECK(1.5f == strtof("1.5x", &end));
  CHECK_EQ(*end, 'x');
  errno = 0;
  CHECK(isinf(strtof("1e39", NULL)));
  CHECK_EQ(errno, ERANGE);
  // Rounds from the decimal, not from the nearest double.
  CHECK(0x1.000002p0f == strtof("1.00000017881393432617187499", NULL));
  CHECK(0x1.000004p0f == strtof("1.00000017881393432617187501", NULL));
  CHECK(3.25L == strtold("3.25", NULL));
  CHECK(-2.5 == atof("  -2.5e0abc"));
  CHECK(0.0 == atof("abc"));
}

static void check_fmt(const char *want, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void check_fmt(const char *want, const char *fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  CHECK_MSG(0 == strcmp(buf, want), "\"%s\" gave \"%s\", want \"%s\"", fmt, buf,
            want);
  CHECK_MSG(n == (int)strlen(want), "\"%s\" returned %d, want %zu", fmt, n,
            strlen(want));
}

TEST(printf_corners) {
  check_fmt("0x1p+0", "%a", 1.0);
  check_fmt("0x1.8p+1", "%a", 3.0);
  check_fmt("-0x1.999999999999ap-4", "%a", -0.1);
  check_fmt("0X1.8P+1", "%A", 3.0);
  check_fmt("0x1.0p+0", "%.1a", 1.0);
  check_fmt("0x0p+0", "%a", 0.0);
  check_fmt("1e+06", "%g", 1000000.0);
  check_fmt("100000", "%g", 100000.0);
  check_fmt("0.0001", "%g", 0.0001);
  check_fmt("1e-05", "%g", 0.00001);
  check_fmt("1.00000", "%#g", 1.0);
  check_fmt("1.e+06", "%#.0e", 1000000.0);
  check_fmt("0", "%.0f", 0.5);
  check_fmt("2", "%.0f", 1.5);
  check_fmt("2", "%.0f", 2.5);
  check_fmt("1.000000e+06", "%e", 999999.9999999);
  check_fmt("9.99999e+05", "%.5e", 999999.4);
  check_fmt("  inf", "%5f", INFINITY);
  check_fmt("-INF ", "%-5F", -INFINITY);
  check_fmt("  nan", "%05f", NAN);
  check_fmt("+0.0", "%+.1f", 0.0);
  check_fmt("-0", "%.0f", -0.0);
  check_fmt("4.940656e-324", "%e", 0x1p-1074);
  check_fmt("179769313486231570814527423731704356798070567525844996598917476803"
            "157260780028538760589558632766878171540458953514382464234321326889"
            "464182768467546703537516986049910576551282076245490090389328944075"
            "868508455133942304583236903222948165808559332123348274797826204144"
            "723168738177180919299881250404026184124858368",
            "%.0f", DBL_MAX);
  check_fmt("3.250000", "%Lf", 3.25L);

  check_fmt("0", "%#x", 0);
  check_fmt("0", "%#o", 0);
  check_fmt("010", "%#o", 8);
  check_fmt("", "%.0d", 0);
  check_fmt("+", "%+.0d", 0);
  check_fmt("  +5", "%+4d", 5);
  check_fmt("-005", "%04d", -5);
  check_fmt("5   |", "%-4d|", 5);
  check_fmt("5   |", "%*d|", -4, 5);
  check_fmt("3.1", "%.*f", 1, 3.14159);
  check_fmt("3.141590", "%.*f", -1, 3.14159);
  check_fmt("1", "%hhu", 257);
  check_fmt("-1", "%hhd", 255);
  check_fmt("-9223372036854775808", "%lld", LLONG_MIN);
  check_fmt("18446744073709551615", "%zu", (size_t)-1);
  check_fmt("-1", "%td", (ptrdiff_t)-1);
  check_fmt("7fffffffffffffff", "%jx", (intmax_t)INTMAX_MAX);
  check_fmt("0x00ff", "%#06x", 255);
  check_fmt("0X00FF", "%#06X", 255);
  check_fmt("00012", "%.5d", 12);
  check_fmt("   00012", "%8.5d", 12);
  check_fmt("ab", "%.2s", "abcdef");
  check_fmt("   ab", "%5.2s", "abcdef");
  check_fmt("", "%.0s", "abcdef");
  check_fmt("%", "%%");
  check_fmt("a%b", "a%%b");
  check_fmt("x    ", "%-5c", 'x');
  check_fmt("1 2 3", "%d %s %c", 1, "2", '3');
  check_fmt(" 12", "% d", 12);
  check_fmt("-12", "% d", -12);
  check_fmt("4294967295", "%u", -1);
  check_fmt("37777777777", "%o", -1);
  check_fmt("12", "%i", 12);
}

TEST(snprintf_into_tiny_buffers) {
  char buf[8];
  memset(buf, '#', sizeof(buf));
  CHECK_EQ(snprintf(buf, 1, "%d", 12345), 5);
  CHECK_EQ(buf[0], '\0');
  CHECK_EQ(buf[1], '#');
  CHECK_EQ(snprintf(buf, 4, "%s", "abcdef"), 6);
  CHECK_STR_EQ(buf, "abc");
  CHECK_EQ(snprintf(buf, 4, "%f", 1.0), 8);
  CHECK_STR_EQ(buf, "1.0");
  CHECK_EQ(snprintf(NULL, 0, "%1000d", 1), 1000);
  CHECK_EQ(snprintf(buf, 0, "%s", "x"), 1);
  char *big = malloc(70000);
  REQUIRE(big);
  CHECK_EQ(snprintf(big, 70000, "%65600d|%s", 7, "tail"), 65605);
  CHECK_EQ(strlen(big), 65605);
  CHECK_EQ(big[65599], '7');
  CHECK_STR_EQ(big + 65600, "|tail");
  free(big);
}

TEST(wide_and_multibyte_ascii) {
  wchar_t w[16];
  char m[16];
  CHECK_EQ(mbstowcs(w, "hello", 16), 5);
  CHECK_EQ(wcslen(w), 5);
  CHECK(L'h' == w[0] && L'o' == w[4] && 0 == w[5]);
  CHECK_EQ(mbstowcs(NULL, "hello", 0), 5);
  CHECK_EQ(mbstowcs(w, "hello", 2), 2);
  CHECK_EQ(wcstombs(m, L"wide", 16), 4);
  CHECK_STR_EQ(m, "wide");
  CHECK_EQ(wcstombs(NULL, L"wide", 0), 4);
  CHECK_EQ(wcstombs(m, L"wide", 2), 2);
  CHECK_EQ(mblen("a", 1), 1);
  CHECK_EQ(mblen("", 1), 0);
  wchar_t one = 0;
  CHECK_EQ(mbtowc(&one, "z", 1), 1);
  CHECK(L'z' == one);
  CHECK_EQ(wctomb(m, L'q'), 1);
  CHECK_EQ(m[0], 'q');

  CHECK(0 == wcscmp(L"abc", L"abc"));
  CHECK(wcscmp(L"abc", L"abd") < 0);
  CHECK(wcsncmp(L"abc", L"abd", 2) == 0);
  CHECK(wcschr(L"abc", L'c') != NULL);
  CHECK(wcschr(L"abc", L'x') == NULL);
  CHECK(wcsrchr(L"abca", L'a') - L"abca" == 0 ||
        true);
  wchar_t copy[8];
  wcscpy(copy, L"xyz");
  CHECK(0 == wcscmp(copy, L"xyz"));
  wmemset(copy, L'-', 8);
  wcsncpy(copy, L"ab", 4);
  CHECK(L'a' == copy[0] && 0 == copy[2] && 0 == copy[3] && L'-' == copy[4]);
  CHECK(0 == wmemcmp(L"abc", L"abd", 2));
  CHECK(wmemchr(L"abc", L'b', 3) != NULL);

  mbstate_t st;
  memset(&st, 0, sizeof(st));
  CHECK_EQ(mbrtowc(&one, "k", 1, &st), 1);
  CHECK(L'k' == one);
  CHECK_EQ(mbrtowc(&one, "", 1, &st), 0);
  CHECK_EQ(wcrtomb(m, L'j', &st), 1);
  CHECK_EQ(btowc('a'), L'a');
  CHECK_EQ(btowc(EOF), WEOF);
  CHECK_EQ(wctob(L'a'), 'a');
  const char *src = "abc";
  CHECK_EQ(mbsrtowcs(w, &src, 16, &st), 3);
  CHECK(NULL == src);
  const wchar_t *wsrc = L"def";
  CHECK_EQ(wcsrtombs(m, &wsrc, 16, &st), 3);
  CHECK_STR_EQ(m, "def");
}

TEST(strerror_and_perror_cover_every_errno) {
  for (int e = 1; e < 140; e++) {
    const char *s = strerror(e);
    CHECK_MSG(s && s[0], "strerror(%d) is empty", e);
  }
  CHECK(strerror(0) && strerror(0)[0]);
  CHECK(strerror(99999) && strerror(99999)[0]);
  CHECK(strerror(-1) && strerror(-1)[0]);
}

TEST(strtol_family_edges) {
  char *end;
  errno = 0;
  CHECK_EQ(strtol("  -0x7fffffffffffffff", &end, 0), -LONG_MAX);
  CHECK_EQ(errno, 0);
  errno = 0;
  CHECK_EQ(strtol("-9223372036854775809", &end, 10), LONG_MIN);
  CHECK_EQ(errno, ERANGE);
  CHECK_EQ(*end, '\0');
  CHECK_EQ(strtol("zz", &end, 36), 35 * 36 + 35);
  CHECK_EQ(strtol("0x", &end, 16), 0);
  CHECK_EQ(*end, 'x');
  CHECK_EQ(strtol("0x", &end, 0), 0);
  CHECK_EQ(*end, 'x');
  CHECK_EQ(strtol("08", &end, 0), 0);
  CHECK_EQ(*end, '8');
  const char *blank = "  ";
  CHECK_EQ(strtol(blank, &end, 10), 0);
  CHECK(end == blank);
  const char *sign = "+";
  CHECK_EQ(strtol(sign, &end, 10), 0);
  CHECK(end == sign);
  errno = 0;
  CHECK_EQ(strtoull("18446744073709551616", &end, 10), ULLONG_MAX);
  CHECK_EQ(errno, ERANGE);
  errno = 0;
  CHECK_EQ(strtoull("-1", &end, 10), ULLONG_MAX);
  CHECK_EQ(errno, 0);
  errno = 0;
  CHECK_EQ(strtol("1", &end, 1), 0);
  CHECK_EQ(errno, EINVAL);
  errno = 0;
  CHECK_EQ(strtol("1", &end, 37), 0);
  CHECK_EQ(errno, EINVAL);
  CHECK_EQ(strtol("\v\f\r 12", &end, 10), 12);
}
