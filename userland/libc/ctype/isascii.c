// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <ctype.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/isascii.html
int isascii(int c) {
  return (unsigned)c < 128;
}
