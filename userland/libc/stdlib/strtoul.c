// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>

int get_value(char c, long base) {
  int r;
  int l = tolower(c);
  if (l >= '0' && l <= '9') {
    r = l - '0';
  } else if (l >= 'a' && l <= 'z') {
    r = (l - 'a') + 10;
  } else {
    return -1;
  }
  if (r >= base) {
    return -1;
  }
  return r;
}

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/strtoul.html
unsigned long strtoul(const char *restrict str, char **restrict endptr,
                      int base) {
  unsigned long ret_value = 0;
  if (endptr) {
    *endptr = (char *)str;
  }

  for (; *str && isspace(*str); str++) {
  }
  if (!*str) {
    return 0;
  }

  bool negate = false;
  if ('-' == *str) {
    negate = true;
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

  bool any = false;
  for (; *str; str++) {
    int val = get_value(*str, base);
    if (-1 == val) {
      break;
    }
    // Before multiplying: the overflowed product has lost the evidence.
    if (ret_value > (ULONG_MAX - (unsigned)val) / (unsigned)base) {
      errno = ERANGE;
      for (; -1 != get_value(*str, base); str++) {
      }
      if (endptr) {
        *endptr = (char *)str;
      }
      return ULONG_MAX;
    }
    ret_value = ret_value * (unsigned)base + (unsigned)val;
    any = true;
  }

  if (any && endptr) {
    *endptr = (char *)str;
  }
  // POSIX negates in unsigned arithmetic: "-1" is ULONG_MAX.
  return negate ? -ret_value : ret_value;
}
