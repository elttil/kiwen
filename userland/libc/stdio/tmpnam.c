// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *tmpnam(char *s) {
  sa_assert_todo(!s);
  s = malloc(100);
  if (!s) {
    return NULL;
  }
  strcpy(s, "/tmp.XXXXXX");
  mkstemp(s);
  return s;
}
