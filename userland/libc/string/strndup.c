// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/strndup.html
char *strndup(const char *s, size_t size) {
  size_t l = strnlen(s, size);
  char *r = malloc(l + 1);
  if (!r) {
    return NULL;
  }
  memcpy(r, s, l);
  r[l] = '\0';
  return r;
}
