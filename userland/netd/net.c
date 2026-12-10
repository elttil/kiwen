// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <string.h>

#include "fsserver.h"
#include "net.h"

struct net_addr net_addr_make(u32 ip, u16 port) {
  return (struct net_addr){
      .family = NET_AF_INET, .port = htons(port), .ip = ip};
}

void net_output(struct fs_server_request *r, void **out, const void *from,
                size_t n) {
  if (*out) {
    memcpy(*out, from, n);
  } else {
    *out = (void *)from;
  }
  r->length = n;
}
