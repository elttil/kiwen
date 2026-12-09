// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>

int get_value(char c, long base);

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/strtoll.html
long long strtoll(const char *restrict str, char **restrict endptr, int base) {
  if (endptr) {
    *endptr = (char *)str;
  }

  for (; *str && isspace(*str); str++) {
  }

  bool negative = false;
  if ('-' == *str) {
    negative = true;
    str++;
  } else if ('+' == *str) {
    str++;
  }

  if ((0 == base || 16 == base) && '0' == str[0] && 'x' == tolower(str[1]) &&
      -1 != get_value(str[2], 16)) {
    str += 2;
    base = 16;
  } else if (0 == base) {
    base = '0' == *str ? 8 : 10;
  }
  if (base < 2 || base > 36) {
    errno = EINVAL;
    return 0;
  }

  unsigned long long limit =
      negative ? (unsigned long long)LLONG_MAX + 1 : LLONG_MAX;
  unsigned long long magnitude = 0;
  bool any = false;
  bool overflow = false;
  for (int val; -1 != (val = get_value(*str, base)); str++) {
    any = true;
    // Before multiplying: the overflowed product has lost the evidence.
    if (overflow || magnitude > (limit - (unsigned)val) / (unsigned)base) {
      overflow = true;
      continue;
    }
    magnitude = magnitude * (unsigned)base + (unsigned)val;
  }

  if (any && endptr) {
    *endptr = (char *)str;
  }
  if (overflow) {
    errno = ERANGE;
    return negative ? LLONG_MIN : LLONG_MAX;
  }
  if (!negative) {
    return (long long)magnitude;
  }
  // LLONG_MIN's magnitude does not fit in a long long.
  return 0 == magnitude ? 0 : -(long long)(magnitude - 1) - 1;
}
