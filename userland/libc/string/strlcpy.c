// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <string.h>

// Copy string s2 to buffer s1 of size n.  At most n-1
// chars will be copied.  Always NUL terminates (unless n == 0).
// Returns strlen(s2); if retval >= n, truncation occurred.
size_t strlcpy(char *s1, const char *s2, size_t n) {
  size_t len = strlen(s2);
  if (0 != n) {
    size_t copy = len < n ? len : n - 1;
    memcpy(s1, s2, copy);
    s1[copy] = '\0';
  }
  return len;
}
