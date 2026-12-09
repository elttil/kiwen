// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <endian.h>
#include <stdint.h>

uint32_t htonl(uint32_t hostlong) {
#if BYTE_ORDER == LITTLE_ENDIAN
  hostlong = (uint32_t)(htons(hostlong >> 16)) |
             (((uint32_t)htons(hostlong & 0xFFFF)) << 16);
#endif
  return hostlong;
}
