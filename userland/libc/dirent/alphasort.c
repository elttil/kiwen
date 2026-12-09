// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dirent.h>

int alphasort(const struct dirent **d1, const struct dirent **d2) {
  // TODO: Actually sort it
  *d2 = *d1;
  return 0;
}
