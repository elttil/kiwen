// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

// No users exist to tell apart, so every process is the one user, uid 0.
uid_t getuid(void) {
  return 0;
}
uid_t geteuid(void) {
  return 0;
}
gid_t getgid(void) {
  return 0;
}
gid_t getegid(void) {
  return 0;
}
