// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <string.h>

char **__env_find(const char *name);

char *getenv(const char *name) {
  char **e = __env_find(name);
  if (!e) {
    return NULL;
  }
  return strchr(*e, '=') + 1;
}
