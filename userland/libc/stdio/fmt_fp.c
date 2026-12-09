// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "stdio/vfprintf.h"

#define BASE 1000000000u
// The exact expansion of the smallest long double has 11514 digits.
#define LIMBS 1300

static const uint32_t pow10_9[10] = {1,      10,      100,      1000,      10000,
                                     100000, 1000000, 10000000, 100000000, 1000000000};

struct out {
  FILE *f;
  int *rc;
  int n;
  char buf[128];
};

static void out_flush(struct out *o) {
  emit(o->f, o->buf, (size_t)o->n, o->rc);
  o->n = 0;
}

static void out_char(struct out *o, char c) {
  if ((int)sizeof(o->buf) == o->n) {
    out_flush(o);
  }
  o->buf[o->n++] = c;
}

static void out_repeat(struct out *o, char c, long count) {
  for (; count > 0; count--) {
    out_char(o, c);
  }
}

static void out_string(struct out *o, const char *s) {
  for (; *s; s++) {
    out_char(o, *s);
  }
}

// value = limb[0..n) in base 10^9, least significant first, times 10^-s10.
struct decimal {
  uint32_t limb[LIMBS];
  long n;
  long s10;
};

static void decimal_mul(struct decimal *d, uint32_t m) {
  uint64_t carry = 0;
  for (long i = 0; i < d->n; i++) {
    uint64_t v = (uint64_t)d->limb[i] * m + carry;
    d->limb[i] = (uint32_t)(v % BASE);
    carry = v / BASE;
  }
  while (carry) {
    d->limb[d->n++] = (uint32_t)(carry % BASE);
    carry /= BASE;
  }
}

// value = m * 2^e2
static void decimal_init(struct decimal *d, uint64_t m, long e2) {
  d->n = 0;
  d->s10 = 0;
  for (; m; m /= BASE) {
    d->limb[d->n++] = (uint32_t)(m % BASE);
  }
  for (; e2 >= 29; e2 -= 29) {
    decimal_mul(d, 1u << 29);
  }
  if (e2 > 0) {
    decimal_mul(d, 1u << e2);
  }
  if (e2 < 0) {
    d->s10 = -e2;
    long k = -e2;
    for (; k >= 13; k -= 13) {
      decimal_mul(d, 1220703125u);
    }
    uint32_t m5 = 1;
    for (; k > 0; k--) {
      m5 *= 5;
    }
    decimal_mul(d, m5);
  }
}

static long decimal_digits(const struct decimal *d) {
  if (0 == d->n) {
    return 0;
  }
  long count = (d->n - 1) * 9;
  for (uint32_t top = d->limb[d->n - 1]; top; top /= 10) {
    count++;
  }
  return count;
}

// Digit at position j counting from the least significant, 0 past either end.
static int digit_at(const struct decimal *d, long j) {
  if (j < 0 || j / 9 >= d->n) {
    return 0;
  }
  return (int)(d->limb[j / 9] / pow10_9[j % 9] % 10);
}

// Digit of the 10^pos place.
static int digit_of(const struct decimal *d, long pos) {
  return digit_at(d, pos + d->s10);
}

// Exponent of the leading digit; 0 for zero.
static long decimal_exponent(const struct decimal *d) {
  long digits = decimal_digits(d);
  return digits ? digits - 1 - d->s10 : 0;
}

static bool nonzero_below(const struct decimal *d, long j) {
  long q = j / 9;
  if (q < d->n && 0 != d->limb[q] % pow10_9[j % 9]) {
    return true;
  }
  for (long i = 0; i < q && i < d->n; i++) {
    if (d->limb[i]) {
      return true;
    }
  }
  return false;
}

// Drops every digit below position j, rounding half to even.
static void decimal_round(struct decimal *d, long j) {
  if (j <= 0) {
    return;
  }
  if (j > decimal_digits(d)) {
    d->n = 0;
    return;
  }
  int r = digit_at(d, j - 1);
  bool up = r > 5 ||
            (5 == r && (nonzero_below(d, j - 1) || (digit_at(d, j) & 1)));
  long q = j / 9;
  if (q >= d->n) {
    memset(d->limb, 0, (size_t)(q + 1) * sizeof(uint32_t));
    d->n = q + 1;
  } else {
    d->limb[q] -= d->limb[q] % pow10_9[j % 9];
    memset(d->limb, 0, (size_t)q * sizeof(uint32_t));
  }
  if (up) {
    long i = q;
    d->limb[i] += pow10_9[j % 9];
    while (d->limb[i] >= BASE) {
      d->limb[i] -= BASE;
      i++;
      if (i == d->n) {
        d->limb[d->n++] = 0;
      }
      d->limb[i]++;
    }
  }
  while (d->n > 0 && 0 == d->limb[d->n - 1]) {
    d->n--;
  }
}

struct layout {
  int width;
  int flags;
  char sign;
};

static void field(struct out *o, const struct layout *l, const char *prefix,
                  long body_length, bool zero_pad) {
  long length = (long)strlen(prefix) + (l->sign ? 1 : 0) + body_length;
  long fill = (l->width > length) ? l->width - length : 0;
  if (!(l->flags & FLAG_LEFT) && !zero_pad) {
    out_repeat(o, ' ', fill);
  }
  if (l->sign) {
    out_char(o, l->sign);
  }
  out_string(o, prefix);
  if (!(l->flags & FLAG_LEFT) && zero_pad) {
    out_repeat(o, '0', fill);
  }
}

static void field_end(struct out *o, const struct layout *l, const char *prefix,
                      long body_length) {
  long length = (long)strlen(prefix) + (l->sign ? 1 : 0) + body_length;
  if ((l->flags & FLAG_LEFT) && l->width > length) {
    out_repeat(o, ' ', l->width - length);
  }
  out_flush(o);
}

static int exponent_digits(long e) {
  int count = 0;
  for (e = (e < 0) ? -e : e; e; e /= 10) {
    count++;
  }
  return (count < 2) ? 2 : count;
}

static void out_exponent(struct out *o, char marker, long e, int min_digits) {
  char buf[24];
  int n = 0;
  out_char(o, marker);
  out_char(o, (e < 0) ? '-' : '+');
  for (e = (e < 0) ? -e : e; e || n < min_digits; e /= 10) {
    buf[n++] = (char)('0' + e % 10);
  }
  while (n > 0) {
    out_char(o, buf[--n]);
  }
}

static void fixed(struct out *o, const struct layout *l,
                  const struct decimal *d, long precision) {
  long x = decimal_exponent(d);
  long integer_digits = (0 == d->n || x < 0) ? 1 : x + 1;
  bool point = precision > 0 || (l->flags & FLAG_ALT);
  long body = integer_digits + (point ? 1 + precision : 0);
  field(o, l, "", body, l->flags & FLAG_ZERO);
  for (long pos = integer_digits - 1; pos >= 0; pos--) {
    out_char(o, (char)('0' + digit_of(d, pos)));
  }
  if (point) {
    out_char(o, '.');
  }
  for (long pos = -1; pos >= -precision; pos--) {
    out_char(o, (char)('0' + digit_of(d, pos)));
  }
  field_end(o, l, "", body);
}

static void scientific(struct out *o, const struct layout *l,
                       const struct decimal *d, long precision, bool upper) {
  long x = decimal_exponent(d);
  bool point = precision > 0 || (l->flags & FLAG_ALT);
  int e_digits = exponent_digits(x);
  long body = 1 + (point ? 1 + precision : 0) + 2 + e_digits;
  field(o, l, "", body, l->flags & FLAG_ZERO);
  out_char(o, (char)('0' + digit_of(d, x)));
  if (point) {
    out_char(o, '.');
  }
  for (long i = 1; i <= precision; i++) {
    out_char(o, (char)('0' + digit_of(d, x - i)));
  }
  out_exponent(o, upper ? 'E' : 'e', x, 2);
  field_end(o, l, "", body);
}

static void hexadecimal(struct out *o, const struct layout *l, uint64_t m,
                        long e2, int precision, bool upper) {
  const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  int lead = 0;
  uint64_t fraction = 0;
  long e = 0;
  if (m) {
    while (!(m >> 63)) {
      m <<= 1;
      e2--;
    }
    lead = 1;
    fraction = m << 1;
    e = e2 + 63;
  }
  int shown;
  if (precision < 0) {
    shown = 0;
    for (uint64_t rest = fraction; rest; rest <<= 4) {
      shown++;
    }
  } else if (precision < 16) {
    shown = precision;
    uint64_t kept, rest, half;
    if (0 == precision) {
      kept = 0;
      rest = fraction;
      half = 1ULL << 63;
    } else {
      int shift = 64 - 4 * precision;
      kept = fraction >> shift;
      rest = fraction & ((1ULL << shift) - 1);
      half = 1ULL << (shift - 1);
    }
    bool odd = (0 == precision) ? (lead & 1) : (kept & 1);
    if (rest > half || (rest == half && odd)) {
      kept++;
      if (0 == precision || kept == (1ULL << (4 * precision))) {
        kept = 0;
        lead++;
      }
    }
    if (2 == lead) {
      lead = 1;
      e++;
    }
    fraction = (0 == precision) ? 0 : kept << (64 - 4 * precision);
  } else {
    shown = precision;
  }
  bool point = shown > 0 || (l->flags & FLAG_ALT);
  long body = 1 + (point ? 1 + shown : 0) + 2 + 1;
  for (long v = (e < 0) ? -e : e; v >= 10; v /= 10) {
    body++;
  }
  const char *prefix = upper ? "0X" : "0x";
  field(o, l, prefix, body, l->flags & FLAG_ZERO);
  out_char(o, digits[lead]);
  if (point) {
    out_char(o, '.');
  }
  for (int i = 0; i < shown; i++) {
    out_char(o, (i < 16) ? digits[(fraction >> (60 - 4 * i)) & 0xF] : '0');
  }
  out_exponent(o, upper ? 'P' : 'p', e, 1);
  field_end(o, l, prefix, body);
}

void __fmt_fp(FILE *f, long double y, int w, int p, int fl, int t, int *rc) {
  union {
    long double v;
    struct {
      uint64_t m;
      uint16_t sign_exponent;
    } parts;
  } u = {.v = y};
  uint64_t m = u.parts.m;
  int exponent = u.parts.sign_exponent & 0x7FFF;
  bool negative = u.parts.sign_exponent >> 15;
  bool upper = (t >= 'A' && t <= 'Z');

  struct out o = {.f = f, .rc = rc, .n = 0};
  struct layout l = {.width = w, .flags = fl, .sign = 0};
  if (negative) {
    l.sign = '-';
  } else if (fl & FLAG_PLUS) {
    l.sign = '+';
  } else if (fl & FLAG_SPACE) {
    l.sign = ' ';
  }

  if (0x7FFF == exponent) {
    const char *word = (m << 1) ? (upper ? "NAN" : "nan")
                                : (upper ? "INF" : "inf");
    field(&o, &l, "", 3, false);
    out_string(&o, word);
    field_end(&o, &l, "", 3);
    return;
  }

  long e2 = (exponent ? exponent : 1) - 16383 - 63;
  if (0 == m) {
    e2 = 0;
  }

  int lower = t | 0x20;
  if ('a' == lower) {
    hexadecimal(&o, &l, m, e2, p, upper);
    return;
  }

  struct decimal d;
  decimal_init(&d, m, e2);
  if ('f' == lower) {
    long precision = (p < 0) ? 6 : p;
    decimal_round(&d, d.s10 - precision);
    fixed(&o, &l, &d, precision);
    return;
  }
  if ('e' == lower) {
    long precision = (p < 0) ? 6 : p;
    if (d.n) {
      decimal_round(&d, decimal_digits(&d) - (precision + 1));
    }
    scientific(&o, &l, &d, precision, upper);
    return;
  }

  long significant = (p < 0) ? 6 : (0 == p) ? 1 : p;
  if (d.n) {
    decimal_round(&d, decimal_digits(&d) - significant);
  }
  long x = decimal_exponent(&d);
  if (significant > x && x >= -4) {
    long precision = significant - 1 - x;
    if (!(fl & FLAG_ALT)) {
      while (precision > 0 && 0 == digit_of(&d, -precision)) {
        precision--;
      }
    }
    fixed(&o, &l, &d, precision);
  } else {
    long precision = significant - 1;
    if (!(fl & FLAG_ALT)) {
      while (precision > 0 && 0 == digit_of(&d, x - precision)) {
        precision--;
      }
    }
    scientific(&o, &l, &d, precision, upper);
  }
}
