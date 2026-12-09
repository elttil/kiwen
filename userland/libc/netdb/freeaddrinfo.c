// SPDX-License-Identifier: 0BSD
// Copyright (C) 2024-2026 Anton Kling <anton@kling.gg>
#include <netdb.h>
#include <stdlib.h>

void freeaddrinfo(struct addrinfo *res) {
  struct addrinfo *p = res;
  for (; p;) {
    struct addrinfo *entry = p;
    p = p->ai_next;
    free(entry->ai_addr);
    free(entry);
  }
}
