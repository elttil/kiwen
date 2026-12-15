// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Past this many significant digits only whether the rest is nonzero can
// change the rounding of a long double.
#define MAX_DECIMAL_DIGITS 12000
#define MAX_HEX_DIGITS 32
#define STACK_WORDS 128

struct format {
  int bits;
  long e_lo;
  long e_max;
};

// value = q * 2^e with q < 2^bits; e_lo is the exponent of the smallest
// subnormal, e_max that of the largest finite value.
static const struct format format_float = {24, -149, 104};
static const struct format format_double = {53, -1074, 971};
static const struct format format_long_double = {64, -16445, 16320};

struct big {
  uint32_t *w;
  size_t n;
};

static void big_trim(struct big *b) {
  while (b->n > 0 && 0 == b->w[b->n - 1]) {
    b->n--;
  }
}

static void big_set(struct big *b, uint32_t v) {
  b->w[0] = v;
  b->n = 1;
  big_trim(b);
}

static void big_copy(struct big *to, const struct big *from) {
  memcpy(to->w, from->w, from->n * sizeof(uint32_t));
  to->n = from->n;
}

static void big_mul_add(struct big *b, uint32_t m, uint32_t add) {
  uint64_t carry = add;
  for (size_t i = 0; i < b->n; i++) {
    uint64_t v = (uint64_t)b->w[i] * m + carry;
    b->w[i] = (uint32_t)v;
    carry = v >> 32;
  }
  if (carry) {
    b->w[b->n++] = (uint32_t)carry;
  }
}

static void big_mul_pow10(struct big *b, long k) {
  static const uint32_t pow10[10] = {1,         10,        100,     1000,
                                     10000,     100000,    1000000, 10000000,
                                     100000000, 1000000000};
  for (; k >= 9; k -= 9) {
    big_mul_add(b, pow10[9], 0);
  }
  big_mul_add(b, pow10[k], 0);
}

static void big_shl(struct big *b, unsigned long bits) {
  if (0 == b->n) {
    return;
  }
  size_t words = bits / 32;
  unsigned shift = bits % 32;
  size_t n = b->n;
  b->w[n + words] = 0;
  for (size_t i = n; i-- > 0;) {
    uint32_t v = b->w[i];
    if (shift) {
      b->w[i + words + 1] |= v >> (32 - shift);
      b->w[i + words] = v << shift;
    } else {
      b->w[i + words] = v;
    }
  }
  memset(b->w, 0, words * sizeof(uint32_t));
  b->n = n + words + 1;
  big_trim(b);
}

static void big_shr1(struct big *b) {
  for (size_t i = 0; i < b->n; i++) {
    uint32_t high = (i + 1 < b->n) ? b->w[i + 1] << 31 : 0;
    b->w[i] = (b->w[i] >> 1) | high;
  }
  big_trim(b);
}

static int big_cmp(const struct big *a, const struct big *b) {
  if (a->n != b->n) {
    return (a->n > b->n) ? 1 : -1;
  }
  for (size_t i = a->n; i-- > 0;) {
    if (a->w[i] != b->w[i]) {
      return (a->w[i] > b->w[i]) ? 1 : -1;
    }
  }
  return 0;
}

// a -= b, where a >= b.
static void big_sub(struct big *a, const struct big *b) {
  uint64_t borrow = 0;
  for (size_t i = 0; i < a->n; i++) {
    uint64_t sub = ((i < b->n) ? b->w[i] : 0) + borrow;
    borrow = (a->w[i] < sub) ? 1 : 0;
    a->w[i] = (uint32_t)((uint64_t)a->w[i] - sub);
  }
  big_trim(a);
}

static long big_bitlen(const struct big *b) {
  if (0 == b->n) {
    return 0;
  }
  return (long)(b->n - 1) * 32 + 32 - __builtin_clz(b->w[b->n - 1]);
}

struct rounded {
  uint64_t q;
  long e;
  bool inexact;
  bool overflow;
};

// q = floor(num / (den * 2^(e - x))), which must be below 2^bits. Returns
// how twice the remainder compares to the divisor, or -2 for no remainder.
static int divide(struct big *a, struct big *b, const struct big *num,
                  const struct big *den, long t, int bits, uint64_t *q_out) {
  big_copy(a, num);
  big_copy(b, den);
  if (t >= 0) {
    big_shl(b, (unsigned long)t);
  } else {
    big_shl(a, (unsigned long)-t);
  }
  big_shl(b, (unsigned long)(bits - 1));
  uint64_t q = 0;
  for (int i = bits - 1; i >= 0; i--) {
    if (big_cmp(a, b) >= 0) {
      big_sub(a, b);
      q |= 1ULL << i;
    }
    if (i > 0) {
      big_shr1(b);
    }
  }
  *q_out = q;
  if (0 == a->n) {
    return -2;
  }
  big_shl(a, 1);
  return big_cmp(a, b);
}

// Rounds num / den * 2^x to the nearest q * 2^e, ties to even.
static struct rounded round_ratio(struct big *a, struct big *b,
                                  const struct big *num, const struct big *den,
                                  long x, const struct format *f) {
  struct rounded r = {0};
  long e = big_bitlen(num) - big_bitlen(den) - f->bits + 1 + x;
  if (e < f->e_lo) {
    e = f->e_lo;
  }
  uint64_t q;
  int half = divide(a, b, num, den, e - x, f->bits, &q);
  if (q < (1ULL << (f->bits - 1)) && e > f->e_lo) {
    e--;
    half = divide(a, b, num, den, e - x, f->bits, &q);
  }
  r.inexact = (-2 != half);
  if (half > 0 || (0 == half && (q & 1))) {
    q++;
    if (64 == f->bits ? 0 == q : q == (1ULL << f->bits)) {
      q = 1ULL << (f->bits - 1);
      e++;
    }
  }
  if (e > f->e_max) {
    r.overflow = true;
  }
  r.q = q;
  r.e = e;
  return r;
}

static bool is_space(char c) {
  return ' ' == c || (c >= '\t' && c <= '\r');
}

static int to_lower(int c) {
  return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

static bool is_digit(char c) {
  return c >= '0' && c <= '9';
}

static int hex_value(char c) {
  if (is_digit(c)) {
    return c - '0';
  }
  int l = to_lower(c);
  if (l >= 'a' && l <= 'f') {
    return l - 'a' + 10;
  }
  return -1;
}

static bool starts_with(const char *s, const char *word) {
  for (; *word; s++, word++) {
    if (to_lower(*s) != *word) {
      return false;
    }
  }
  return true;
}

// Reads [eEpP][+-]digits when digits follow, saturating far outside any
// exponent that could matter.
static const char *parse_exponent(const char *s, char marker, long *out) {
  *out = 0;
  if (to_lower(*s) != marker) {
    return s;
  }
  const char *p = s + 1;
  bool negative = false;
  if ('+' == *p || '-' == *p) {
    negative = ('-' == *p);
    p++;
  }
  if (!is_digit(*p)) {
    return s;
  }
  long v = 0;
  for (; is_digit(*p); p++) {
    if (v < 100000000) {
      v = v * 10 + (*p - '0');
    }
  }
  *out = negative ? -v : v;
  return p;
}

static long double finish(struct rounded r, const struct format *f,
                          bool negative) {
  if (r.overflow) {
    errno = ERANGE;
    return negative ? -HUGE_VALL : HUGE_VALL;
  }
  if (0 == r.q || (r.inexact && r.q < (1ULL << (f->bits - 1)))) {
    errno = ERANGE;
  }
  long double v = ldexpl((long double)r.q, (int)r.e);
  return negative ? -v : v;
}

static long double underflow(bool negative) {
  errno = ERANGE;
  return negative ? -0.0L : 0.0L;
}

static long double overflow(bool negative) {
  errno = ERANGE;
  return negative ? -HUGE_VALL : HUGE_VALL;
}

static long double parse_hex(const char *s, const char **end, bool negative,
                             const struct format *f) {
  uint32_t num_w[STACK_WORDS], den_w[STACK_WORDS];
  uint32_t a_w[STACK_WORDS], b_w[STACK_WORDS];
  struct big num = {num_w, 0}, den = {den_w, 0};
  struct big a = {a_w, 0}, b = {b_w, 0};
  long exp2 = 0;
  long kept = 0;
  bool sticky = false;
  bool nonzero = false;
  bool fraction = false;
  for (;; s++) {
    if ('.' == *s && !fraction) {
      fraction = true;
      continue;
    }
    int v = hex_value(*s);
    if (v < 0) {
      break;
    }
    if (!nonzero && 0 == v) {
      if (fraction) {
        exp2 -= 4;
      }
      continue;
    }
    nonzero = true;
    if (kept < MAX_HEX_DIGITS) {
      big_mul_add(&num, 16, (uint32_t)v);
      kept++;
      if (fraction) {
        exp2 -= 4;
      }
    } else {
      sticky |= (0 != v);
      if (!fraction) {
        exp2 += 4;
      }
    }
  }
  long p;
  s = parse_exponent(s, 'p', &p);
  *end = s;
  if (!nonzero) {
    return negative ? -0.0L : 0.0L;
  }
  if (sticky) {
    big_mul_add(&num, 2, 1);
    exp2--;
  }
  exp2 += p;
  long mag = big_bitlen(&num) + exp2;
  if (mag - 1 > f->e_max + f->bits) {
    return overflow(negative);
  }
  if (mag < f->e_lo) {
    return underflow(negative);
  }
  big_set(&den, 1);
  return finish(round_ratio(&a, &b, &num, &den, exp2, f), f, negative);
}

static long double parse_decimal(const char *s, const char **end, bool negative,
                                 const struct format *f) {
  const char *start = s;
  long exp10 = 0;
  long kept = 0;
  bool any = false;
  bool sticky = false;
  bool nonzero = false;
  bool fraction = false;
  for (;; s++) {
    if ('.' == *s && !fraction) {
      fraction = true;
      continue;
    }
    if (!is_digit(*s)) {
      break;
    }
    any = true;
    if (!nonzero && '0' == *s) {
      if (fraction) {
        exp10--;
      }
      continue;
    }
    nonzero = true;
    if (kept < MAX_DECIMAL_DIGITS) {
      kept++;
      if (fraction) {
        exp10--;
      }
    } else {
      sticky |= ('0' != *s);
      if (!fraction) {
        exp10++;
      }
    }
  }
  if (!any) {
    *end = NULL;
    return 0;
  }
  long e;
  s = parse_exponent(s, 'e', &e);
  *end = s;
  if (!nonzero) {
    return negative ? -0.0L : 0.0L;
  }
  long k = exp10 + e - (sticky ? 1 : 0);
  long digits = kept + (sticky ? 1 : 0);
  long mag = digits + k;
  if (mag - 1 > 4932) {
    return overflow(negative);
  }
  if (mag <= -4951) {
    return underflow(negative);
  }

  long bits = digits * 3322 / 1000 + 64;
  bits += (k > 0) ? k * 3322 / 1000 + 64 : 0;
  bits += (k < 0) ? -k * 3322 / 1000 + 64 : 64;
  size_t words = (size_t)(bits + 2 * 64 + 128) / 32 + 4;
  uint32_t stack[4 * STACK_WORDS];
  uint32_t *pool = stack;
  if (words > STACK_WORDS) {
    pool = malloc(4 * words * sizeof(uint32_t));
    if (!pool) {
      errno = ENOMEM;
      return 0;
    }
  } else {
    words = STACK_WORDS;
  }
  struct big num = {pool, 0}, den = {pool + words, 0};
  struct big a = {pool + 2 * words, 0}, b = {pool + 3 * words, 0};

  long taken = 0;
  uint32_t chunk = 0;
  uint32_t scale = 1;
  for (const char *p = start; taken < kept; p++) {
    if ('.' == *p || (0 == taken && '0' == *p)) {
      continue;
    }
    chunk = chunk * 10 + (uint32_t)(*p - '0');
    scale *= 10;
    taken++;
    if (1000000000 == scale || taken == kept) {
      big_mul_add(&num, scale, chunk);
      chunk = 0;
      scale = 1;
    }
  }
  if (sticky) {
    big_mul_add(&num, 10, 1);
  }
  big_set(&den, 1);
  if (k > 0) {
    big_mul_pow10(&num, k);
  } else if (k < 0) {
    big_mul_pow10(&den, -k);
  }
  struct rounded r = round_ratio(&a, &b, &num, &den, 0, f);
  if (pool != stack) {
    free(pool);
  }
  return finish(r, f, negative);
}

static long double convert(const char *nptr, char **endptr,
                           const struct format *f) {
  const char *s = nptr;
  while (is_space(*s)) {
    s++;
  }
  bool negative = false;
  if ('+' == *s || '-' == *s) {
    negative = ('-' == *s);
    s++;
  }
  const char *end = s;
  long double v;
  if (starts_with(s, "inf")) {
    end = s + (starts_with(s, "infinity") ? 8 : 3);
    v = negative ? -INFINITY : INFINITY;
  } else if (starts_with(s, "nan")) {
    end = s + 3;
    if ('(' == *end) {
      const char *p = end + 1;
      while (is_digit(*p) || '_' == *p ||
             (to_lower(*p) >= 'a' && to_lower(*p) <= 'z')) {
        p++;
      }
      if (')' == *p) {
        end = p + 1;
      }
    }
    v = negative ? -NAN : NAN;
  } else if ('0' == s[0] && 'x' == to_lower(s[1]) &&
             (hex_value(s[2]) >= 0 || ('.' == s[2] && hex_value(s[3]) >= 0))) {
    v = parse_hex(s + 2, &end, negative, f);
  } else {
    v = parse_decimal(s, &end, negative, f);
    if (!end) {
      end = nptr;
    }
  }
  if (endptr) {
    *endptr = (char *)end;
  }
  return v;
}

float strtof(const char *__restrict nptr, char **__restrict endptr) {
  return (float)convert(nptr, endptr, &format_float);
}

double strtod(const char *__restrict nptr, char **__restrict endptr) {
  return (double)convert(nptr, endptr, &format_double);
}

long double strtold(const char *__restrict nptr, char **__restrict endptr) {
  return convert(nptr, endptr, &format_long_double);
}
