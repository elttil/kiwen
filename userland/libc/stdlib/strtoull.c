// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>

// Defined in strtoul.c.
int get_value(char c, long base);

unsigned long long strtoull(const char *restrict str, char **restrict endptr,
                            int base) {
  unsigned long long ret_value = 0;
  if (endptr) {
    *endptr = (char *)str;
  }

  for (; *str && isspace(*str); str++) {
  }
  if (!*str) {
    return 0;
  }

  int negate = 0;
  if ('-' == *str) {
    negate = 1;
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

  int any = 0;
  for (; *str; str++) {
    int val = get_value(*str, base);
    if (-1 == val) {
      break;
    }
    // Before multiplying: the overflowed product has lost the evidence.
    if (ret_value > (ULLONG_MAX - (unsigned)val) / (unsigned)base) {
      errno = ERANGE;
      ret_value = ULLONG_MAX;
      // Still consume the remaining digits so endptr lands correctly.
      for (; -1 != get_value(*str, base); str++) {
      }
      if (endptr) {
        *endptr = (char *)str;
      }
      return ret_value;
    }
    ret_value = ret_value * (unsigned)base + (unsigned)val;
    any = 1;
  }

  if (any && endptr) {
    *endptr = (char *)str;
  }
  // strtoull negates in unsigned arithmetic, per the standard.
  return negate ? -ret_value : ret_value;
}
