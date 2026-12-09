// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/
int atoi(const char *str) {
  return (int)strtol(str, (char **)NULL, 10);
}
