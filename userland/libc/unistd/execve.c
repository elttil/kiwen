// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

int execve(const char *pathname, char *const argv[], char *const envp[]) {
  char **saved = environ;
  environ = (char **)envp;
  int rc = execv(pathname, argv);
  environ = saved;
  return rc;
}
