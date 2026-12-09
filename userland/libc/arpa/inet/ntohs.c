// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <endian.h>
#include <stdint.h>

uint16_t ntohs(uint16_t nl) {
  return htons(nl);
}
