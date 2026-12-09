// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

void *bsearch(const void *key, const void *base, size_t nel, size_t width,
              int (*compar)(const void *, const void *)) {
  const char *p = base;
  while (nel > 0) {
    size_t mid = nel / 2;
    const char *candidate = p + mid * width;
    int rc = compar(key, candidate);
    if (0 == rc) {
      return (void *)candidate;
    }
    if (rc > 0) {
      p = candidate + width;
      nel -= mid + 1;
    } else {
      nel = mid;
    }
  }
  return NULL;
}
