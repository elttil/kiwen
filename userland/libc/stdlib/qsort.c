// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

typedef int (*compare_fn)(const void *, const void *);

static void swap_bytes(unsigned char *a, unsigned char *b, size_t width) {
  while (width--) {
    unsigned char t = *a;
    *a++ = *b;
    *b++ = t;
  }
}

static void merge_sort(unsigned char *base, unsigned char *tmp, size_t nel,
                       size_t width, compare_fn compar) {
  if (nel < 2) {
    return;
  }
  if (nel <= 8) {
    for (size_t i = 1; i < nel; i++) {
      for (size_t j = i; j > 0 &&
                         compar(base + (j - 1) * width, base + j * width) > 0;
           j--) {
        swap_bytes(base + (j - 1) * width, base + j * width, width);
      }
    }
    return;
  }
  size_t left = nel / 2;
  merge_sort(base, tmp, left, width, compar);
  merge_sort(base + left * width, tmp, nel - left, width, compar);

  unsigned char *a = base;
  unsigned char *a_end = base + left * width;
  unsigned char *b = a_end;
  unsigned char *b_end = base + nel * width;
  unsigned char *out = tmp;
  // Ties take from the left run, which keeps the sort stable.
  while (a < a_end && b < b_end) {
    if (compar(b, a) < 0) {
      memcpy(out, b, width);
      b += width;
    } else {
      memcpy(out, a, width);
      a += width;
    }
    out += width;
  }
  memcpy(out, a, (size_t)(a_end - a));
  out += a_end - a;
  memcpy(out, b, (size_t)(b_end - b));
  memcpy(base, tmp, nel * width);
}

static void sift_down(unsigned char *base, size_t root, size_t nel,
                      size_t width, compare_fn compar) {
  for (;;) {
    size_t child = 2 * root + 1;
    if (child >= nel) {
      return;
    }
    if (child + 1 < nel &&
        compar(base + child * width, base + (child + 1) * width) < 0) {
      child++;
    }
    if (compar(base + root * width, base + child * width) >= 0) {
      return;
    }
    swap_bytes(base + root * width, base + child * width, width);
    root = child;
  }
}

static void heap_sort(unsigned char *base, size_t nel, size_t width,
                      compare_fn compar) {
  for (size_t i = nel / 2; i > 0; i--) {
    sift_down(base, i - 1, nel, width, compar);
  }
  for (size_t end = nel - 1; end > 0; end--) {
    swap_bytes(base, base + end * width, width);
    sift_down(base, 0, end, width, compar);
  }
}

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/qsort.html
void qsort(void *base, size_t nel, size_t width, compare_fn compar) {
  if (nel < 2 || 0 == width) {
    return;
  }
  unsigned char *tmp = malloc(nel * width);
  if (tmp) {
    merge_sort(base, tmp, nel, width, compar);
    free(tmp);
    return;
  }
  heap_sort(base, nel, width, compar);
}
