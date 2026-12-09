// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>

in_addr_t inet_addr(const char *cp) {
  struct in_addr addr;
  if (1 != inet_pton(AF_INET, cp, &addr)) {
    return INADDR_NONE;
  }
  return addr.s_addr;
}
