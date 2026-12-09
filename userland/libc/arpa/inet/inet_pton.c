// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

int inet_pton(int af, const char *restrict src, void *restrict dst) {
  if (AF_INET != af) {
    errno = EAFNOSUPPORT;
    return -1;
  }
  uint8_t octets[4];
  for (int i = 0; i < 4; i++) {
    if (i > 0 && '.' != *src++) {
      return 0;
    }
    const char *start = src;
    unsigned value = 0;
    for (; '0' <= *src && *src <= '9'; src++) {
      value = value * 10 + (*src - '0');
      if (src - start >= 3 || value > 255) {
        return 0;
      }
    }
    // Other libcs' inet_addr() read a leading zero as octal.
    if (src == start || (src - start > 1 && '0' == *start)) {
      return 0;
    }
    octets[i] = value;
  }
  if ('\0' != *src) {
    return 0;
  }
  memcpy(dst, octets, sizeof(octets));
  return 1;
}
