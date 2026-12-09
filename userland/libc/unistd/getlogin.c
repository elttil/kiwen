// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <pwd.h>
#include <unistd.h>

char *getlogin(void) {
  struct passwd *pw = getpwuid(getuid());
  return pw ? pw->pw_name : NULL;
}
