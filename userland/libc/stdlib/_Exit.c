// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <unistd.h>

void _Exit(int status) {
  _exit(status);
}
