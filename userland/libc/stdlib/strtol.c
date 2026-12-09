// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/strtol.html
long strtol(const char *restrict str, char **restrict endptr, int base) {
  long long value = strtoll(str, endptr, base);
  if (value > LONG_MAX) {
    errno = ERANGE;
    return LONG_MAX;
  }
  if (value < LONG_MIN) {
    errno = ERANGE;
    return LONG_MIN;
  }
  return (long)value;
}
