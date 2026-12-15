// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "guard.h"
#include "harness.h"

static void ref_fill(void *p, unsigned char c, size_t n) {
  unsigned char *d = p;
  for (size_t i = 0; i < n; i++) {
    d[i] = c;
  }
}

static void ref_copy(void *dst, const void *src, size_t n) {
  unsigned char *d = dst;
  const unsigned char *s = src;
  for (size_t i = 0; i < n; i++) {
    d[i] = s[i];
  }
}

static void ref_move(void *dst, const void *src, size_t n) {
  unsigned char *d = dst;
  const unsigned char *s = src;
  if (d < s) {
    for (size_t i = 0; i < n; i++) {
      d[i] = s[i];
    }
  } else {
    for (size_t i = n; i > 0; i--) {
      d[i - 1] = s[i - 1];
    }
  }
}

static size_t ref_diff(const void *a, const void *b, size_t n) {
  const unsigned char *x = a, *y = b;
  for (size_t i = 0; i < n; i++) {
    if (x[i] != y[i]) {
      return i;
    }
  }
  return n;
}

static int sign(int v) {
  return (v > 0) - (v < 0);
}

static void pattern(unsigned char *p, size_t n, unsigned seed) {
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)(seed + i * 37 + (i >> 3));
    p[i] = c ? c : 0x81;
  }
}

#define AREA 192

TEST(memcpy_every_alignment_and_length) {
  _Alignas(16) unsigned char src[AREA], dst[AREA], want[AREA];
  pattern(src, AREA, 1);
  for (size_t so = 0; so < 16; so++) {
    for (size_t doff = 0; doff < 16; doff++) {
      for (size_t n = 0; n <= 70; n++) {
        ref_fill(dst, 0xee, AREA);
        ref_fill(want, 0xee, AREA);
        ref_copy(want + doff, src + so, n);
        void *r = memcpy(dst + doff, src + so, n);
        size_t at = ref_diff(dst, want, AREA);
        if (r != dst + doff || at != AREA) {
          CHECK_MSG(false, "memcpy(dst+%zu, src+%zu, %zu): ret %+td, byte %zu",
                    doff, so, n, (unsigned char *)r - dst, at);
          return;
        }
      }
    }
  }
}

TEST(memset_every_alignment_length_and_value) {
  static const int values[] = {0, 0x5a, 0x7f, 0x80, 0xff, -1, 0x1ab};
  _Alignas(16) unsigned char buf[AREA], want[AREA];
  for (size_t v = 0; v < sizeof(values) / sizeof(values[0]); v++) {
    for (size_t off = 0; off < 16; off++) {
      for (size_t n = 0; n <= 70; n++) {
        ref_fill(buf, 0x11, AREA);
        ref_fill(want, 0x11, AREA);
        ref_fill(want + off, (unsigned char)values[v], n);
        void *r = memset(buf + off, values[v], n);
        size_t at = ref_diff(buf, want, AREA);
        if (r != buf + off || at != AREA) {
          CHECK_MSG(false, "memset(buf+%zu, %#x, %zu): ret %+td, byte %zu", off,
                    values[v], n, (unsigned char *)r - buf, at);
          return;
        }
      }
    }
  }
}

TEST(memmove_overlap_both_directions) {
  _Alignas(16) unsigned char buf[AREA], want[AREA];
  for (size_t so = 0; so <= 40; so++) {
    for (size_t doff = 0; doff <= 40; doff++) {
      for (size_t n = 0; n <= 70; n++) {
        pattern(buf, AREA, (unsigned)(so + doff));
        ref_copy(want, buf, AREA);
        ref_move(want + doff, want + so, n);
        void *r = memmove(buf + doff, buf + so, n);
        size_t at = ref_diff(buf, want, AREA);
        if (r != buf + doff || at != AREA) {
          CHECK_MSG(false, "memmove(buf+%zu, buf+%zu, %zu): ret %+td, byte %zu",
                    doff, so, n, (unsigned char *)r - buf, at);
          return;
        }
      }
    }
  }
}

TEST(memmove_larger_than_a_stack) {
  size_t n = 4u << 20;
  unsigned char *buf = malloc(n + 64);
  REQUIRE(buf);
  for (size_t i = 0; i < n + 64; i++) {
    buf[i] = (unsigned char)(i * 131 + (i >> 12));
  }
  memmove(buf + 17, buf, n);
  for (size_t i = 0; i < n; i++) {
    unsigned char want = (unsigned char)(i * 131 + (i >> 12));
    if (buf[i + 17] != want) {
      CHECK_MSG(false, "forward move: byte %zu is %02x, want %02x", i,
                buf[i + 17], want);
      break;
    }
  }
  memmove(buf, buf + 17, n);
  for (size_t i = 0; i < n; i++) {
    unsigned char want = (unsigned char)(i * 131 + (i >> 12));
    if (buf[i] != want) {
      CHECK_MSG(false, "backward move: byte %zu is %02x, want %02x", i, buf[i],
                want);
      break;
    }
  }
  free(buf);
}

TEST(memcmp_sign_position_and_alignment) {
  _Alignas(16) unsigned char a[AREA], b[AREA];
  for (size_t ao = 0; ao < 16; ao++) {
    for (size_t bo = 0; bo < 16; bo++) {
      for (size_t n = 0; n <= 70; n++) {
        pattern(a, AREA, 3);
        ref_copy(b + bo, a + ao, n + 1);
        if (0 != memcmp(a + ao, b + bo, n)) {
          CHECK_MSG(false, "memcmp(a+%zu, b+%zu, %zu) of equal bytes != 0", ao,
                    bo, n);
          return;
        }
        if (n == 0) {
          continue;
        }
        size_t spots[] = {0, n / 2, n - 1};
        for (size_t s = 0; s < 3; s++) {
          size_t p = spots[s];
          unsigned char save_a = a[ao + p], save_b = b[bo + p];
          a[ao + p] = 0x80;
          b[bo + p] = 0x7f;
          int gt = memcmp(a + ao, b + bo, n);
          int lt = memcmp(b + bo, a + ao, n);
          int before = memcmp(a + ao, b + bo, p);
          a[ao + p] = save_a;
          b[bo + p] = save_b;
          if (gt <= 0 || lt >= 0 || before != 0) {
            CHECK_MSG(false,
                      "memcmp a+%zu b+%zu n=%zu, 0x80 vs 0x7f at %zu: %d, "
                      "%d reversed, %d before it",
                      ao, bo, n, p, gt, lt, before);
            return;
          }
        }
      }
    }
  }
}

TEST(memcmp_and_memchr_stop_at_n) {
  unsigned char other[64];
  for (size_t n = 1; n <= 64; n++) {
    unsigned char *tail = guard_tail(n);
    pattern(tail, n, 9);
    ref_copy(other, tail, n);
    CHECK_EQ(memcmp(tail, other, n), 0);
    CHECK_EQ(memcmp(other, tail, n), 0);
    CHECK(NULL == memchr(tail, 0, n));
    tail[n - 1] = 0;
    CHECK(tail + n - 1 == memchr(tail, 0, n));
  }
}

TEST(memchr_every_byte_value) {
  _Alignas(16) unsigned char buf[AREA];
  for (int v = 0; v < 256; v++) {
    for (size_t off = 0; off < 16; off++) {
      for (size_t n = 0; n <= 40; n++) {
        ref_fill(buf, (unsigned char)(v + 1), AREA);
        size_t spots[] = {n, 0, n / 2, n ? n - 1 : 0};
        for (size_t s = 0; s < 4; s++) {
          size_t p = spots[s];
          ref_fill(buf + off, (unsigned char)(v + 1), n + 1);
          buf[off + n] = (unsigned char)v;
          if (p < n) {
            buf[off + p] = (unsigned char)v;
          }
          void *want = (p < n) ? buf + off + p : NULL;
          void *got = memchr(buf + off, v, n);
          void *wide = memchr(buf + off, v + 256, n);
          void *neg = memchr(buf + off, v - 256, n);
          if (got != want || wide != want || neg != want) {
            CHECK_MSG(false,
                      "memchr(buf+%zu, %#x, %zu), byte at %zu: got %td, "
                      "%td as %#x, %td as %d; want %td",
                      off, v, n, p, got ? (unsigned char *)got - buf : -1,
                      wide ? (unsigned char *)wide - buf : -1, v + 256,
                      neg ? (unsigned char *)neg - buf : -1, v - 256,
                      want ? (unsigned char *)want - buf : -1);
            return;
          }
        }
      }
    }
  }
}

TEST(strlen_strnlen_every_alignment) {
  _Alignas(16) char buf[AREA];
  for (size_t off = 0; off < 16; off++) {
    for (size_t n = 0; n <= 70; n++) {
      pattern((unsigned char *)buf, AREA, (unsigned)n);
      buf[off + n] = '\0';
      size_t got = strlen(buf + off);
      size_t lim_short = strnlen(buf + off, n / 2);
      size_t lim_exact = strnlen(buf + off, n);
      size_t lim_long = strnlen(buf + off, n + 5);
      if (got != n || lim_short != n / 2 || lim_exact != n || lim_long != n) {
        CHECK_MSG(false,
                  "off %zu len %zu: strlen %zu, strnlen(n/2) %zu, (n) %zu, "
                  "(n+5) %zu",
                  off, n, got, lim_short, lim_exact, lim_long);
        return;
      }
    }
  }
  for (size_t n = 1; n <= 64; n++) {
    char *tail = (char *)guard_tail(n);
    pattern((unsigned char *)tail, n, 5);
    CHECK_EQ(strnlen(tail, n), n);
    tail[n - 1] = '\0';
    CHECK_EQ(strlen(tail), n - 1);
  }
}

TEST(strchr_strrchr_positions_and_terminator) {
  _Alignas(16) char buf[AREA];
  for (size_t off = 0; off < 16; off++) {
    for (size_t n = 0; n <= 40; n++) {
      ref_fill(buf, 'x', AREA);
      buf[off + n] = '\0';
      char *s = buf + off;
      if (strchr(s, 'q') || strrchr(s, 'q')) {
        CHECK_MSG(false, "found an absent char, off %zu len %zu", off, n);
        return;
      }
      if (strchr(s, '\0') != s + n || strrchr(s, '\0') != s + n) {
        CHECK_MSG(false, "'\\0' not at the terminator, off %zu len %zu", off,
                  n);
        return;
      }
      if (n >= 2) {
        s[0] = (char)0xe9;
        s[n - 1] = (char)0xe9;
        char *first = strchr(s, 0xe9);
        char *last = strrchr(s, 0xe9);
        char *first_neg = strchr(s, (char)0xe9);
        if (first != s || last != s + n - 1 || first_neg != s) {
          CHECK_MSG(false, "0xe9 off %zu len %zu: strchr %td strrchr %td", off,
                    n, first ? first - s : -1, last ? last - s : -1);
          return;
        }
        if (strchr(s, 'x' + 256) != (n > 2 ? s + 1 : NULL)) {
          CHECK_MSG(false, "strchr(s, 'x' + 256) does not convert to char");
          return;
        }
      }
    }
  }
}

TEST(strcmp_strncmp_compare_unsigned) {
  CHECK_EQ(strcmp("", ""), 0);
  CHECK_EQ(strcmp("abc", "abc"), 0);
  CHECK_LT(strcmp("abc", "abd"), 0);
  CHECK_GT(strcmp("abd", "abc"), 0);
  CHECK_GT(strcmp("abc", "ab"), 0);
  CHECK_LT(strcmp("ab", "abc"), 0);
  CHECK_GT(strcmp("\x80", "\x7f"), 0);
  CHECK_GT(strcmp("a\xff", "a\x01"), 0);
  CHECK_LT(strcmp("", "\x80"), 0);
  CHECK_EQ(strncmp("abc", "abd", 2), 0);
  CHECK_LT(strncmp("abc", "abd", 3), 0);
  CHECK_EQ(strncmp("abc", "xyz", 0), 0);
  CHECK_EQ(strncmp("ab\0x", "ab\0y", 4), 0);
  CHECK_GT(strncmp("\xfe", "\x01", 1), 0);
  CHECK_LT(strncmp("ab", "abc", 5), 0);

  _Alignas(16) char a[AREA], b[AREA];
  for (size_t ao = 0; ao < 16; ao++) {
    for (size_t bo = 0; bo < 16; bo++) {
      for (size_t n = 1; n <= 40; n++) {
        pattern((unsigned char *)a, AREA, 2);
        a[ao + n] = '\0';
        ref_copy(b + bo, a + ao, n + 1);
        b[bo + n - 1] = (char)0xc0;
        a[ao + n - 1] = 0x40;
        int r = strcmp(a + ao, b + bo);
        int rn = strncmp(a + ao, b + bo, n);
        int rn_short = strncmp(a + ao, b + bo, n - 1);
        if (sign(r) != -1 || sign(rn) != -1 || rn_short != 0) {
          CHECK_MSG(false, "a+%zu b+%zu len %zu: strcmp %d strncmp %d, %d", ao,
                    bo, n, r, rn, rn_short);
          return;
        }
      }
    }
  }

  char *tail = (char *)guard_tail(4);
  ref_copy(tail, "abcd", 4);
  CHECK_EQ(strncmp(tail, "abcd", 4), 0);
  CHECK_EQ(strncmp("abcdef", tail, 4), 0);
}

TEST(strncpy_pads_and_does_not_terminate) {
  char buf[16];
  ref_fill(buf, 'X', sizeof(buf));
  CHECK(strncpy(buf, "ab", 6) == buf);
  CHECK_MEM_EQ(buf, "ab\0\0\0\0XX", 8);

  ref_fill(buf, 'X', sizeof(buf));
  strncpy(buf, "abcdef", 3);
  CHECK_MEM_EQ(buf, "abcXX", 5);

  ref_fill(buf, 'X', sizeof(buf));
  strncpy(buf, "abc", 3);
  CHECK_MEM_EQ(buf, "abcX", 4);

  ref_fill(buf, 'X', sizeof(buf));
  strncpy(buf, "abc", 0);
  CHECK_EQ(buf[0], 'X');

  ref_fill(buf, 'X', sizeof(buf));
  strncpy(buf, "", 4);
  CHECK_MEM_EQ(buf, "\0\0\0\0X", 5);
}

TEST(strlcpy_truncates_returns_source_length) {
  for (size_t n = 0; n <= 9; n++) {
    char buf[16];
    ref_fill(buf, 'X', sizeof(buf));
    size_t r = strlcpy(buf, "hello", n);
    CHECK_EQ(r, 5);
    if (n > 0) {
      size_t kept = n - 1 < 5 ? n - 1 : 5;
      CHECK_MSG(ref_diff(buf, "hello", kept) == kept,
                "strlcpy n=%zu: prefix differs", n);
      CHECK_MSG(buf[kept] == '\0', "strlcpy n=%zu: no NUL at %zu (%#x)", n,
                kept, (unsigned char)buf[kept]);
    }
    for (size_t i = n; i < sizeof(buf); i++) {
      if ('X' != buf[i]) {
        CHECK_MSG(false, "strlcpy n=%zu wrote byte %zu (%#x)", n, i,
                  (unsigned char)buf[i]);
        break;
      }
    }
  }
}

TEST(strcat_strncat) {
  char buf[32] = "foo";
  CHECK(strcat(buf, "bar") == buf);
  CHECK_STR_EQ(buf, "foobar");
  CHECK(strcat(buf, "") == buf);
  CHECK_STR_EQ(buf, "foobar");

  char b2[32] = "ab";
  ref_fill(b2 + 3, 'X', sizeof(b2) - 3);
  CHECK(strncat(b2, "cdef", 2) == b2);
  CHECK_MEM_EQ(b2, "abcd\0X", 6);
  strncat(b2, "xy", 10);
  CHECK_STR_EQ(b2, "abcdxy");
  strncat(b2, "zzz", 0);
  CHECK_STR_EQ(b2, "abcdxy");

  char *tail = (char *)guard_tail(3);
  ref_copy(tail, "pqr", 3);
  char b3[16] = "s";
  strncat(b3, tail, 3);
  CHECK_STR_EQ(b3, "spqr");
}

TEST(strtok_delimiter_runs_and_changes) {
  char s[] = "  ,a,,bc, d ,";
  CHECK(strtok(s, " ,") == s + 3);
  CHECK_STR_EQ(s + 3, "a");
  char *t = strtok(NULL, " ,");
  CHECK(t == s + 6);
  CHECK_STR_EQ(t, "bc");
  t = strtok(NULL, " ,");
  CHECK_STR_EQ(t, "d");
  CHECK(NULL == strtok(NULL, " ,"));
  CHECK(NULL == strtok(NULL, " ,"));

  char empty[] = "";
  CHECK(NULL == strtok(empty, ","));
  char only[] = ",,,";
  CHECK(NULL == strtok(only, ","));

  char kv[] = "a=b;c";
  CHECK_STR_EQ(strtok(kv, "="), "a");
  CHECK_STR_EQ(strtok(NULL, ";"), "b");
  CHECK_STR_EQ(strtok(NULL, ";"), "c");
  CHECK(NULL == strtok(NULL, ";"));

  char whole[] = "token";
  CHECK(strtok(whole, ",") == whole);
  CHECK_STR_EQ(whole, "token");
  CHECK(NULL == strtok(NULL, ","));
}

TEST(strstr_edge_cases) {
  const char *h = "abc";
  CHECK(strstr(h, "") == h);
  const char *e = "";
  CHECK(strstr(e, "") == e);
  CHECK(NULL == strstr("", "a"));
  CHECK(NULL == strstr("abc", "abcd"));
  const char *aa = "aaaab";
  CHECK(strstr(aa, "aab") == aa + 2);
  const char *ab = "abcabd";
  CHECK(strstr(ab, "abd") == ab + 3);
  const char *bab = "abab";
  CHECK(strstr(bab, "bab") == bab + 1);
  const char *end = "xxxy";
  CHECK(strstr(end, "y") == end + 3);
  CHECK(strstr(end, "xxxy") == end);
  CHECK(NULL == strstr(end, "xxyx"));
  const char *hi = "a\xe9\xff";
  CHECK(strstr(hi, "\xff") == hi + 2);

  char *tail = (char *)guard_tail(6);
  ref_copy(tail, "xxxab", 6);
  CHECK(NULL == strstr(tail, "abc"));
  CHECK(strstr(tail, "ab") == tail + 3);
}

TEST(strcasecmp_lowercases_both_sides) {
  CHECK_EQ(strcasecmp("Hello", "hELLO"), 0);
  CHECK_EQ(strcasecmp("", ""), 0);
  CHECK_LT(strcasecmp("abc", "ABD"), 0);
  CHECK_GT(strcasecmp("a", ""), 0);
  CHECK_GT(strcasecmp("ZEBRA", "apple"), 0);
  CHECK_LT(strcasecmp("[", "A"), 0);
  CHECK_LT(strcasecmp("_", "Z"), 0);
  CHECK_EQ(strncasecmp("ABCx", "abcy", 3), 0);
  CHECK_LT(strncasecmp("ABCx", "abcy", 4), 0);
  CHECK_EQ(strncasecmp("x", "y", 0), 0);
  CHECK_EQ(strncasecmp("ab", "AB", 10), 0);
  CHECK_LT(strncasecmp("ab", "ABc", 10), 0);
}

TEST(strspn_strcspn_strpbrk) {
  CHECK_EQ(strspn("aabbc", "ab"), 4);
  CHECK_EQ(strspn("", "ab"), 0);
  CHECK_EQ(strspn("abc", ""), 0);
  CHECK_EQ(strspn("abc", "cba"), 3);
  CHECK_EQ(strspn("\xe9\xe9x", "\xe9"), 2);
  CHECK_EQ(strcspn("abc", ""), 3);
  CHECK_EQ(strcspn("abcd", "dc"), 2);
  CHECK_EQ(strcspn("", "x"), 0);
  CHECK_EQ(strcspn("abc", "a"), 0);
  CHECK_EQ(strcspn("ab\xffz", "\xff"), 2);
  const char *s = "hello";
  CHECK(strpbrk(s, "lo") == s + 2);
  CHECK(strpbrk(s, "oh") == s);
  CHECK(NULL == strpbrk(s, "xyz"));
  CHECK(NULL == strpbrk(s, ""));
  CHECK(NULL == strpbrk("", "a"));
}

TEST(strdup_strndup) {
  const char *src = "hello";
  char *d = strdup(src);
  REQUIRE(d);
  CHECK(d != src);
  CHECK_STR_EQ(d, "hello");
  free(d);
  d = strdup("");
  REQUIRE(d);
  CHECK_STR_EQ(d, "");
  free(d);

  char big[3000];
  pattern((unsigned char *)big, sizeof(big) - 1, 4);
  big[sizeof(big) - 1] = '\0';
  d = strdup(big);
  REQUIRE(d);
  CHECK_STR_EQ(d, big);
  free(d);

  static const struct {
    size_t n;
    const char *want;
  } cases[] = {{0, ""}, {1, "h"}, {3, "hel"}, {5, "hello"}, {10, "hello"}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    d = strndup("hello", cases[i].n);
    REQUIRE(d);
    CHECK_MSG(0 == strcmp(d, cases[i].want),
              "strndup(\"hello\", %zu): \"%.*s\", want \"%s\"", cases[i].n,
              (int)strnlen(d, 16), d, cases[i].want);
    free(d);
  }
}

TEST(strndup_reads_at_most_size) {
  free(strndup("warm", 2));
  char *tail = (char *)guard_tail(4);
  ref_copy(tail, "abcd", 4);
  char *d = strndup(tail, 4);
  REQUIRE(d);
  CHECK_MEM_EQ(d, "abcd", 5);
  free(d);
  d = strndup(tail, 2);
  REQUIRE(d);
  CHECK_MEM_EQ(d, "ab", 3);
  free(d);
}

static size_t ref_strlen(const char *s) {
  size_t n = 0;
  while (s[n]) {
    n++;
  }
  return n;
}

STRESS_TEST(string_random_ops_vs_reference) {
  enum { SIZE = 4096 };
  unsigned char *buf = malloc(SIZE), *want = malloc(SIZE);
  REQUIRE(buf && want);
  uint64_t state = test_seed();
  for (size_t i = 0; i < SIZE; i++) {
    buf[i] = want[i] = (unsigned char)test_rand(&state);
  }
  uint64_t rounds = test_scale(20000);
  for (uint64_t r = 0; r < rounds; r++) {
    size_t a = test_rand(&state) % SIZE;
    size_t b = test_rand(&state) % SIZE;
    size_t limit = SIZE - (a > b ? a : b);
    size_t n = limit ? test_rand(&state) % (limit < 300 ? limit : 300) : 0;
    int op = (int)(test_rand(&state) % 5);
    unsigned char c = (unsigned char)test_rand(&state);
    switch (op) {
    case 0:
      memmove(buf + a, buf + b, n);
      ref_move(want + a, want + b, n);
      break;
    case 1:
      memset(buf + a, c, n);
      ref_fill(want + a, c, n);
      break;
    case 2:
      if (a + n <= b || b + n <= a) {
        memcpy(buf + a, buf + b, n);
        ref_copy(want + a, want + b, n);
      }
      break;
    case 3: {
      unsigned char *got = memchr(buf + a, c, n);
      unsigned char *ref = NULL;
      for (size_t i = 0; i < n; i++) {
        if (want[a + i] == c) {
          ref = buf + a + i;
          break;
        }
      }
      if (got != ref) {
        CHECK_MSG(false, "round %llu: memchr(+%zu, %#x, %zu) %td want %td",
                  (unsigned long long)r, a, c, n, got ? got - buf : -1,
                  ref ? ref - buf : -1);
        goto out;
      }
      break;
    }
    case 4:
      buf[SIZE - 1] = want[SIZE - 1] = 0;
      if (strlen((char *)buf + a) != ref_strlen((char *)want + a)) {
        CHECK_MSG(false, "round %llu: strlen(+%zu) mismatch",
                  (unsigned long long)r, a);
        goto out;
      }
      break;
    }
    size_t at = ref_diff(buf, want, SIZE);
    if (at != SIZE) {
      CHECK_MSG(false, "round %llu op %d a=%zu b=%zu n=%zu: byte %zu differs",
                (unsigned long long)r, op, a, b, n, at);
      goto out;
    }
  }
out:
  free(buf);
  free(want);
}
